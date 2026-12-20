#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/JobRunner.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "TestTempDir.hpp"

namespace
{
using alfs::runner::JobOptions;
using alfs::runner::JobRunner;
using alfs::runner::JobState;
using alfs::runner::OutputStream;
using namespace std::chrono_literals;

/// @brief Runs a shell script as a job and waits for it.
/// @param script Script for `/bin/sh -c`.
/// @param events_fd Event descriptor of the child, or -1.
/// @return The finished job.
/// @throws std::runtime_error If the shell cannot be started.
std::unique_ptr<JobRunner> run_script(const std::string &script, int events_fd = -1)
{
    JobOptions options;
    options.argv = {"/bin/sh", "-c", script};
    options.events_fd = events_fd;
    auto job = std::make_unique<JobRunner>(std::move(options));
    job->start();
    assert(job->wait(10s));
    return job;
}

/// @brief Collects the text of the lines of one stream.
/// @param job Finished job.
/// @param stream Stream to collect.
/// @return Texts in order.
/// @throws None.
std::vector<std::string> texts(const JobRunner &job, OutputStream stream)
{
    std::vector<std::string> collected;
    for (const alfs::runner::OutputLine &line : job.lines())
    {
        if (line.stream == stream)
        {
            collected.push_back(line.text);
        }
    }
    return collected;
}

/// @brief Checks output capture, exit codes, blank lines, carriage returns, and sanitizing.
/// @throws None.
void test_capture()
{
    const auto job = run_script("printf 'one\\n\\ntwo'; echo err >&2; "
                                "printf '10%%\\r50%%\\r\\033[1mdone\\033[0m\\r\\n'; exit 3");
    const alfs::runner::JobStatus status = job->status();
    assert(status.state == JobState::Exited && status.exit_code == 3 && !status.succeeded());
    assert(alfs::runner::describe_job_status(status) == "failed (exit 3)");
    const std::vector<std::string> out = texts(*job, OutputStream::Stdout);
    // "two" has no newline, so the redraws that follow replace it; the last state stays.
    assert((out == std::vector<std::string>{"one", "", "done"}));
    assert(texts(*job, OutputStream::Stderr) == std::vector<std::string>{"err"});
    assert(texts(*job, OutputStream::Notice).back() == "Finished: failed (exit 3)");

    const auto progress = run_script(R"(printf 'a\rb\rfinal\n')");
    assert(texts(*progress, OutputStream::Stdout) == std::vector<std::string>{"final"});
    assert(progress->status().succeeded());
    assert(alfs::runner::describe_job_status(progress->status()) == "ok");

    assert(alfs::runner::sanitize_output_line("\x1b[31mred\x1b[0m\ta\x07") == "red     a");
}

/// @brief Checks that events written to the event descriptor are parsed and others ignored.
/// @throws None.
void test_events_pipe()
{
    const auto job = run_script(R"(echo '{"event":"step","id":"x","status":"ok"}' >&3; )"
                                R"(echo 'not json' >&3; echo '[1]' >&3; )"
                                R"(echo '{"event":7}' >&3; )"
                                R"(echo '{"event":"finished","exit_code":0}' >&3)",
                                3);
    const std::vector<nlohmann::json> events = job->events();
    // An object with a mistyped "event" is kept, but never matches a type.
    assert(events.size() == 2 || events.size() == 3);
    const std::optional<nlohmann::json> step = job->last_event("step");
    const std::optional<nlohmann::json> finished = job->last_event("finished");
    assert(step.has_value() && step->at("id") == "x");
    assert(finished.has_value() && finished->at("exit_code") == 0);
    assert(!job->last_event("started"));
}

/// @brief Checks that a missing program is reported by `start`.
/// @throws None.
void test_start_failure()
{
    JobOptions options;
    options.argv = {"/nonexistent/alfs-program"};
    JobRunner job(std::move(options));
    bool threw = false;
    try
    {
        job.start();
    }
    catch (const std::runtime_error &error)
    {
        threw = std::string(error.what()).find("No such file") != std::string::npos;
    }
    assert(threw);
    assert(job.status().state == JobState::FailedToStart && job.status().finished());

    // A failed start leaves no descriptor open, while the runner still exists.
    const auto open_descriptors = []
    {
        std::size_t count = 0;
        for ([[maybe_unused]] const auto &entry :
             std::filesystem::directory_iterator("/proc/self/fd"))
        {
            ++count;
        }
        return count;
    };
    const std::size_t before = open_descriptors();
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        JobOptions failing;
        failing.argv = {"/nonexistent/alfs-program"};
        failing.events_fd = 3;
        JobRunner failed(std::move(failing));
        try
        {
            failed.start();
        }
        catch (const std::runtime_error &)
        {
            // Ignored: the start is expected to fail; only the descriptors matter.
        }
        assert(open_descriptors() == before);
    }
}

/// @brief Checks that a child without newlines cannot grow a line without bound,
///        and that an oversized event line is dropped without losing the next one.
/// @throws None.
void test_long_lines()
{
    const auto job = run_script("head -c 200000 /dev/zero | tr '\\0' a; echo; echo next");
    const std::vector<std::string> out = texts(*job, OutputStream::Stdout);
    std::size_t total = 0;
    for (std::size_t index = 0; index + 1 < out.size(); ++index)
    {
        assert(out[index].size() <= std::size_t{64} * 1024);
        total += out[index].size();
    }
    assert(out.size() >= 4 && total == 200000 && out.back() == "next");

    const auto events =
        run_script(R"({ printf '{"event":"big","x":"'; head -c 2000000 /dev/zero | tr '\0' a; )"
                   R"(printf '"}\n'; echo '{"event":"after"}'; } >&3)",
                   3);
    assert(events->events().size() == 1 && events->last_event("after").has_value());
}

/// @brief Checks Stop: SIGINT ends a normal child; SIGTERM follows when SIGINT is ignored.
/// @throws None.
void test_stop()
{
    std::atomic<int> updates = 0;
    JobOptions options;
    // No shell: dash (Ubuntu's /bin/sh) catches SIGINT and then execs the last
    // command of -c, so a SIGINT arriving just before that exec is lost and only
    // the SIGTERM after stop_timeout (5 s) ends the job.
    options.argv = {"sleep", "30"};
    options.on_update = [&updates]
    {
        ++updates;
    };
    JobRunner job(std::move(options));
    job.start();
    assert(job.pid() > 0);
    job.stop(); // a no-op once finished; here the child still runs
    assert(job.wait(5s));
    assert(job.status().state == JobState::Signaled && job.status().signal == SIGINT);
    assert(alfs::runner::describe_job_status(job.status()) == "stopped (SIGINT)");
    assert(updates > 0);

    JobOptions stubborn;
    stubborn.argv = {"/bin/sh", "-c", "trap '' INT; echo trapped; sleep 30"};
    stubborn.stop_timeout = 300ms;
    JobRunner ignoring(std::move(stubborn));
    ignoring.start();
    // Wait for the shell to say its trap is installed, however slow the host
    // (sanitizers, a parallel test run); a fixed sleep would race.
    const auto trap_deadline = std::chrono::steady_clock::now() + 10s;
    const auto trapped = [&ignoring]
    {
        const std::vector<alfs::runner::OutputLine> lines = ignoring.lines();
        return std::ranges::any_of(lines, [](const alfs::runner::OutputLine &line)
                                   { return line.text == "trapped"; });
    };
    while (!trapped() && std::chrono::steady_clock::now() < trap_deadline)
        std::this_thread::sleep_for(5ms);
    assert(trapped());
    const auto begin = std::chrono::steady_clock::now();
    ignoring.stop();
    assert(ignoring.wait(5s));
    assert(ignoring.status().state == JobState::Signaled && ignoring.status().signal == SIGTERM);
    assert(std::chrono::steady_clock::now() - begin >= 300ms);
    bool term_notice = false;
    for (const std::string &line : texts(ignoring, OutputStream::Notice))
    {
        term_notice = term_notice || line.find("SIGTERM") != std::string::npos;
    }
    assert(term_notice);
}

/// @brief Stopping a menu job also stops an untimed run_subprocess helper.
void test_stop_subprocess()
{
    const alfs::test::TempDir directory("alfs-job-subprocess");
    JobOptions options;
    options.argv = {"/proc/self/exe", "--subprocess-helper", directory.path().string()};
    JobRunner job(std::move(options));
    job.start();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!std::filesystem::exists(directory / "ready") &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    const bool ready = std::filesystem::exists(directory / "ready");
    job.stop();
    const bool finished = job.wait(5s);
    std::this_thread::sleep_for(3s);
    assert(ready && finished && !std::filesystem::exists(directory / "survived"));
}

/// @brief Checks that only the newest `max_lines` lines are kept.
/// @throws None.
void test_line_limit()
{
    JobOptions options;
    options.argv = {"/bin/sh", "-c", "for i in 1 2 3 4 5 6 7 8 9 10; do echo $i; done"};
    options.max_lines = 4;
    JobRunner job(std::move(options));
    job.start();
    assert(job.wait(10s));
    const std::vector<alfs::runner::OutputLine> lines = job.lines();
    assert(lines.size() == 4);
    assert(lines.front().text == "8" && lines.back().stream == OutputStream::Notice);
    assert(job.dropped_lines() == 7);
}

/// @brief Checks the event stream writer on a file and its error handling.
/// @throws None.
void test_event_stream()
{
    const std::filesystem::path path = alfs::test::make_temp_file("alfs-test-events", ".jsonl");
    std::filesystem::remove(path);
    alfs::runner::EventStream stream;
    stream.step("dropped", "Not open", "ok", ""); // a closed stream drops events
    stream.open(path.string());
    assert(stream.is_open());
    stream.started("doctor", {"alfs-builder", "doctor"});
    stream.message("info", "hello\nworld");
    alfs::runner::ProgressSnapshot snapshot;
    snapshot.done = 2;
    snapshot.total = 5;
    snapshot.node_id = "lfs:gcc";
    snapshot.eta_seconds = 90;
    stream.progress(snapshot);
    stream.summary("Plan", {{"Build steps", "12"}}, {"first", "second"});
    stream.finished(2);
    stream.close();
    stream.finished(0); // dropped
    std::ifstream input(path);
    std::vector<nlohmann::json> events;
    for (std::string line; std::getline(input, line);)
    {
        const std::optional<nlohmann::json> event = alfs::runner::parse_event_line(line);
        assert(event.has_value());
        events.push_back(*event);
    }
    assert(events.size() == 5);
    assert(events[0]["event"] == "started" && events[0]["argv"].size() == 2);
    assert(events[1]["text"] == "hello\nworld");
    assert(events[2]["eta_seconds"] == 90 && events[2]["node_id"] == "lfs:gcc");
    assert(events[3]["event"] == "summary" && events[3]["title"] == "Plan");
    assert(events[3]["items"][0]["label"] == "Build steps" &&
           events[3]["items"][0]["value"] == "12");
    assert(events[3]["warnings"].size() == 2);
    assert(events[4]["status"] == "failed" && events[4]["exit_code"] == 2);
    assert(events[4].contains("time_ms") && events[4]["v"] == alfs::runner::kEventSchemaVersion);
    std::filesystem::remove(path);

    bool threw = false;
    try
    {
        stream.open("fd:abc");
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    assert(threw && !stream.is_open());
    assert(!alfs::runner::parse_event_line("{\"event\":3}"));
    assert(!alfs::runner::parse_event_line("garbage"));
}

/// @brief Checks the live line: an unfinished output line is shown until it ends.
/// @throws None.
void test_live_line()
{
    JobOptions options;
    options.argv = {"/bin/sh", "-c", "printf 'Receiving 10%%\\rReceiving 50%%'; sleep 1; echo"};
    JobRunner job(std::move(options));
    job.start();
    bool seen = false;
    for (int attempt = 0; attempt < 100 && !seen; ++attempt)
    {
        seen = job.live_line() == "Receiving 50%";
        std::this_thread::sleep_for(10ms);
    }
    assert(seen);
    assert(job.wait(10s));
    assert(job.live_line().empty());
    assert((texts(job, OutputStream::Stdout) == std::vector<std::string>{"Receiving 50%"}));
}

/// @brief Runs `alfs-builder --events fd:3 doctor` the way the menu does.
/// @throws None.
void test_builder_job()
{
    JobOptions options;
    options.argv = {ALFS_BUILDER_PATH, "--events",  "fd:3", "doctor",
                    "--no-probe",      "--feature", "core"};
    options.events_fd = 3;
    JobRunner job(std::move(options));
    job.start();
    assert(job.wait(30s));
    const std::optional<nlohmann::json> started = job.last_event("started");
    const std::optional<nlohmann::json> finished = job.last_event("finished");
    assert(started && started->at("command") == "doctor");
    assert(finished && finished->at("exit_code") == job.status().exit_code);
    assert(job.last_event("step").has_value());
    assert(!texts(job, OutputStream::Stdout).empty());
}
} // namespace

/// @brief Verifies the job runner (capture, events, stop) and the event stream writer.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--subprocess-helper")
    {
        alfs::core::SubprocessRequest request;
        request.argv = {"/bin/sh", "-c", "echo ready > ready; sleep 2; echo survived > survived"};
        request.working_directory = argv[2];
        request.output = alfs::core::SubprocessOutput::Inherit;
        return alfs::core::run_subprocess(request).exit_code;
    }
    test_capture();
    test_events_pipe();
    test_start_failure();
    test_long_lines();
    test_stop();
    test_stop_subprocess();
    test_line_limit();
    test_event_stream();
    test_live_line();
    test_builder_job();
    std::cout << "All job runner tests passed!\n";
    return 0;
}
