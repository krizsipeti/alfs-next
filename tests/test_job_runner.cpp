#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/JobRunner.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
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

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

using alfs::runner::JobOptions;
using alfs::runner::JobRunner;
using alfs::runner::JobState;
using alfs::runner::OutputStream;
using namespace std::chrono_literals;

/// @brief Runs a shell script as a job and waits for it.
/// @param script Script for `/bin/sh -c`.
/// @param events_fd Event descriptor of the child, or -1.
/// @return The finished job.
/// @throws std::runtime_error If the shell cannot be started or a check fails.
std::unique_ptr<JobRunner> run_script(const std::string &script, int events_fd = -1)
{
    JobOptions options;
    options.argv = {"/bin/sh", "-c", script};
    options.events_fd = events_fd;
    auto job = std::make_unique<JobRunner>(std::move(options));
    job->start();
    require(job->wait(10s), "the job finishes within 10 seconds");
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
/// @throws std::runtime_error If a check fails.
void test_capture()
{
    const auto job = run_script("printf 'one\\n\\ntwo'; echo err >&2; "
                                "printf '10%%\\r50%%\\r\\033[1mdone\\033[0m\\r\\n'; exit 3");
    const alfs::runner::JobStatus status = job->status();
    require(status.state == JobState::Exited && status.exit_code == 3 && !status.succeeded(),
            "the exit code 3 is a failure");
    require(alfs::runner::describe_job_status(status) == "failed (exit 3)",
            "a failed job is described with its exit code");
    const std::vector<std::string> out = texts(*job, OutputStream::Stdout);
    // "two" has no newline, so the redraws that follow replace it; the last state stays.
    require(out == std::vector<std::string>{"one", "", "done"},
            "redraws replace an unfinished line, leaving its last state, and blank lines stay");
    require(texts(*job, OutputStream::Stderr) == std::vector<std::string>{"err"},
            "stderr is captured on its own");
    require(texts(*job, OutputStream::Notice).back() == "Finished: failed (exit 3)",
            "the last notice reports the failure");

    const auto progress = run_script(R"(printf 'a\rb\rfinal\n')");
    require(texts(*progress, OutputStream::Stdout) == std::vector<std::string>{"final"},
            "carriage returns keep only the final state of a line");
    require(progress->status().succeeded(), "a job that exits with 0 succeeds");
    require(alfs::runner::describe_job_status(progress->status()) == "ok",
            "a successful job is described as ok");

    require(alfs::runner::sanitize_output_line("\x1b[31mred\x1b[0m\ta\x07") == "red     a",
            "sanitizing drops escape sequences and bells and turns tabs into spaces");
}

/// @brief Checks that events written to the event descriptor are parsed and others ignored.
/// @throws std::runtime_error If a check fails.
void test_events_pipe()
{
    const auto job = run_script(R"(echo '{"event":"step","id":"x","status":"ok"}' >&3; )"
                                R"(echo 'not json' >&3; echo '[1]' >&3; )"
                                R"(echo '{"event":7}' >&3; )"
                                R"(echo '{"event":"finished","exit_code":0}' >&3)",
                                3);
    const std::vector<nlohmann::json> events = job->events();
    // An object with a mistyped "event" is kept, but never matches a type.
    require(events.size() == 2 || events.size() == 3,
            "the event objects are kept and other lines ignored");
    const std::optional<nlohmann::json> step = job->last_event("step");
    const std::optional<nlohmann::json> finished = job->last_event("finished");
    require(step.has_value() && step->at("id") == "x", "the step event is parsed");
    require(finished.has_value() && finished->at("exit_code") == 0, "the finished event is parsed");
    require(!job->last_event("started"), "no started event was written");
}

/// @brief Checks that a missing program is reported by `start`.
/// @throws std::runtime_error If a check fails.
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
    require(threw, "a missing program is reported with its error");
    require(job.status().state == JobState::FailedToStart && job.status().finished(),
            "a failed start leaves the job finished in FailedToStart");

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
        require(open_descriptors() == before, "a failed start leaves no descriptor open");
    }
}

/// @brief Checks that a child without newlines cannot grow a line without bound,
///        and that an oversized event line is dropped without losing the next one.
/// @throws std::runtime_error If a check fails.
void test_long_lines()
{
    const auto job = run_script("head -c 200000 /dev/zero | tr '\\0' a; echo; echo next");
    const std::vector<std::string> out = texts(*job, OutputStream::Stdout);
    std::size_t total = 0;
    for (std::size_t index = 0; index + 1 < out.size(); ++index)
    {
        require(out[index].size() <= std::size_t{64} * 1024,
                "a line without newlines is cut at 64 KiB");
        total += out[index].size();
    }
    require(out.size() >= 4 && total == 200000 && out.back() == "next",
            "the cut lines keep all of the output, followed by the next line");

    const auto events =
        run_script(R"({ printf '{"event":"big","x":"'; head -c 2000000 /dev/zero | tr '\0' a; )"
                   R"(printf '"}\n'; echo '{"event":"after"}'; } >&3)",
                   3);
    require(events->events().size() == 1 && events->last_event("after").has_value(),
            "an event line over 1 MiB is dropped without losing the next event");
}

/// @brief Checks Stop: SIGINT ends a normal child; SIGTERM follows when SIGINT is ignored.
/// @throws std::runtime_error If a check fails.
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
    require(job.pid() > 0, "the job has a process");
    job.stop(); // a no-op once finished; here the child still runs
    require(job.wait(5s), "the stopped job ends within 5 seconds");
    require(job.status().state == JobState::Signaled && job.status().signal == SIGINT,
            "Stop ends a normal child with SIGINT");
    require(alfs::runner::describe_job_status(job.status()) == "stopped (SIGINT)",
            "a stopped job is described with its signal");
    require(updates > 0, "the update callback is called");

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
    require(trapped(), "the child traps SIGINT before the stop");
    const auto begin = std::chrono::steady_clock::now();
    ignoring.stop();
    require(ignoring.wait(5s), "the job that ignores SIGINT ends within 5 seconds");
    require(ignoring.status().state == JobState::Signaled && ignoring.status().signal == SIGTERM,
            "SIGTERM follows when SIGINT is ignored");
    require(std::chrono::steady_clock::now() - begin >= 300ms,
            "SIGTERM comes only after the SIGINT grace time");
    bool term_notice = false;
    for (const std::string &line : texts(ignoring, OutputStream::Notice))
    {
        term_notice = term_notice || line.find("SIGTERM") != std::string::npos;
    }
    require(term_notice, "a notice reports the SIGTERM");
}

/// @brief Stopping a menu job also stops an untimed run_subprocess helper.
/// @throws std::runtime_error If a check fails.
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
    require(ready && finished && !std::filesystem::exists(directory / "survived"),
            "stopping a job also stops its untimed run_subprocess() helper");
}

/// @brief Checks that only the newest `max_lines` lines are kept.
/// @throws std::runtime_error If a check fails.
void test_line_limit()
{
    JobOptions options;
    options.argv = {"/bin/sh", "-c", "for i in 1 2 3 4 5 6 7 8 9 10; do echo $i; done"};
    options.max_lines = 4;
    JobRunner job(std::move(options));
    job.start();
    require(job.wait(10s), "the job finishes within 10 seconds");
    const std::vector<alfs::runner::OutputLine> lines = job.lines();
    require(lines.size() == 4, "only the newest max_lines lines are kept");
    require(lines.front().text == "8" && lines.back().stream == OutputStream::Notice,
            "the oldest kept line is 8 and the newest the finish notice");
    require(job.dropped_lines() == 7, "the dropped lines are counted");
}

/// @brief Checks the event stream writer on a file and its error handling.
/// @throws std::runtime_error If a check fails.
void test_event_stream()
{
    const std::filesystem::path path = alfs::test::make_temp_file("alfs-test-events", ".jsonl");
    std::filesystem::remove(path);
    alfs::runner::EventStream stream;
    stream.step("dropped", "Not open", "ok", ""); // a closed stream drops events
    stream.open(path.string());
    require(stream.is_open(), "the event stream opens a file");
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
        require(event.has_value(), "every line of the event file is an event");
        events.push_back(*event);
    }
    require(events.size() == 5, "the closed stream dropped its event and the open one wrote five");
    require(events[0]["event"] == "started" && events[0]["argv"].size() == 2,
            "the started event lists the arguments");
    require(events[1]["text"] == "hello\nworld", "a multi-line text is kept whole");
    require(events[2]["eta_seconds"] == 90 && events[2]["node_id"] == "lfs:gcc",
            "the progress event has its ETA and node");
    require(events[3]["event"] == "summary" && events[3]["title"] == "Plan",
            "the summary event has its title");
    require(events[3]["items"][0]["label"] == "Build steps" &&
                events[3]["items"][0]["value"] == "12",
            "the summary items keep their labels and values");
    require(events[3]["warnings"].size() == 2, "the summary keeps its warnings");
    require(events[4]["status"] == "failed" && events[4]["exit_code"] == 2,
            "the finished event has its status and exit code");
    require(events[4].contains("time_ms") && events[4]["v"] == alfs::runner::kEventSchemaVersion,
            "every event has its time and schema version");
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
    require(threw && !stream.is_open(),
            "an invalid descriptor target is refused and leaves the stream closed");
    require(!alfs::runner::parse_event_line("{\"event\":3}"),
            "an event with a mistyped name is not parsed");
    require(!alfs::runner::parse_event_line("garbage"), "a line that is no JSON is not parsed");
}

/// @brief Checks the live line: an unfinished output line is shown until it ends.
/// @throws std::runtime_error If a check fails.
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
    require(seen, "the unfinished line is shown as the live line");
    require(job.wait(10s), "the job finishes within 10 seconds");
    require(job.live_line().empty(), "the live line is cleared when the line ends");
    require(texts(job, OutputStream::Stdout) == std::vector<std::string>{"Receiving 50%"},
            "the finished line is kept once");
}

/// @brief Runs `alfs-builder --events fd:3 doctor` the way the menu does.
/// @throws std::runtime_error If a check fails.
void test_builder_job()
{
    JobOptions options;
    options.argv = {ALFS_BUILDER_PATH, "--events",  "fd:3", "doctor",
                    "--no-probe",      "--feature", "core"};
    options.events_fd = 3;
    JobRunner job(std::move(options));
    job.start();
    require(job.wait(30s), "doctor finishes within 30 seconds");
    const std::optional<nlohmann::json> started = job.last_event("started");
    const std::optional<nlohmann::json> finished = job.last_event("finished");
    require(started && started->at("command") == "doctor", "the started event names doctor");
    require(finished && finished->at("exit_code") == job.status().exit_code,
            "the finished event has the job's exit code");
    require(job.last_event("step").has_value(), "doctor reports its steps as events");
    require(!texts(job, OutputStream::Stdout).empty(), "doctor prints to stdout");
}
} // namespace

/// @brief Verifies the job runner (capture, events, stop) and the event stream writer.
///
/// @param argc Argument count.
/// @param argv `--subprocess-helper <directory>` when test_stop_subprocess runs this program as
///             its helper; otherwise case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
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
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("capture", test_capture);
    cases.run("events_pipe", test_events_pipe);
    cases.run("start_failure", test_start_failure);
    cases.run("long_lines", test_long_lines);
    cases.run("stop", test_stop);
    cases.run("stop_subprocess", test_stop_subprocess);
    cases.run("line_limit", test_line_limit);
    cases.run("event_stream", test_event_stream);
    cases.run("live_line", test_live_line);
    cases.run("builder_job", test_builder_job);
    return cases.finish();
}
