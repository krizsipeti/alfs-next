#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildMonitor.hpp"
#include "alfs/runner/DetachedProcess.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/TargetSystem.hpp"
#include "alfs/tui/BuildPreflight.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::runner::BuildMonitor;
using alfs::runner::BuildRunState;
using alfs::runner::PackageRunStatus;
using alfs::tui::CheckLevel;

using alfs::test::require;

/// @brief Creates an empty scratch directory.
/// @param name Directory name below the temporary directory.
/// @return Directory path.
/// @throws std::filesystem::filesystem_error If it cannot be created.
std::filesystem::path scratch_directory(const std::string &name)
{
    const std::filesystem::path directory = alfs::test::make_temp_dir(name);
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    return directory;
}

/// @brief Appends text to a file without a trailing newline.
/// @param path File path.
/// @param text Text to append.
/// @throws None.
void append(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream(path, std::ios::app) << text;
}

/// @brief Serializes one event as a line of the event file.
/// @param event Event fields without `v`.
/// @return JSON line with a newline.
/// @throws None.
std::string line(nlohmann::json event)
{
    event["v"] = 1;
    return event.dump() + "\n";
}

/// @brief Creates a plan whose packages run one shell command each.
/// @param ids Node IDs in build order.
/// @return Build plan.
/// @throws None.
alfs::core::BuildPlan make_plan(const std::vector<std::string> &ids)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    for (const std::string &id : ids)
    {
        alfs::core::PackageNode node;
        node.node_id = id;
        node.name = id + "-1.0";
        node.context = alfs::core::ExecContext::HostCrossUser;
        node.estimated_sbu = 1.0;
        node.estimated_disk_mb = 10.0;
        node.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        plan.execution_order.push_back(id);
        plan.nodes.emplace(id, std::move(node));
    }
    return plan;
}

/// @brief Reads every event of an event file.
/// @param path Event file.
/// @return Parsed events.
/// @throws nlohmann::json::parse_error If a line is not JSON.
std::vector<nlohmann::json> read_events(const std::filesystem::path &path)
{
    std::vector<nlohmann::json> events;
    std::ifstream input(path);
    for (std::string text; std::getline(input, text);)
    {
        events.push_back(nlohmann::json::parse(text));
    }
    return events;
}

/// @brief Finds the first event of a type.
/// @param events Events.
/// @param type Event type.
/// @return The event, or null.
/// @throws None.
nlohmann::json first_event(const std::vector<nlohmann::json> &events, const std::string &type)
{
    const auto found = std::ranges::find_if(events, [&type](const nlohmann::json &event)
                                            { return event.value("event", "") == type; });
    return found == events.end() ? nlohmann::json(nullptr) : *found;
}

/// @brief Checks the replay of a synthetic event file, including a line written in two parts.
/// @throws std::runtime_error If the view is wrong.
void test_monitor_replays_event_file()
{
    const std::filesystem::path directory = scratch_directory("alfs-monitor-replay");
    const std::filesystem::path events = directory / "events.jsonl";
    BuildMonitor monitor(events);
    require(!monitor.update() && monitor.view().state == BuildRunState::None,
            "a missing file is no build");
    append(events, line({{"event", "started"},
                         {"command", "build"},
                         {"pid", ::getpid()},
                         {"argv", {"alfs-builder", "build"}},
                         {"time_ms", 1000}}));
    append(events, line({{"event", "build_started"},
                         {"time_ms", 1000},
                         {"estimated_disk_mb", 30.0},
                         {"nodes",
                          {{{"id", "t:a"}, {"name", "A"}, {"estimated_sbu", 1.0}},
                           {{"id", "t:b"}, {"name", "B"}, {"estimated_sbu", 2.0}},
                           {{"id", "t:c"}, {"name", "C"}, {"estimated_sbu", 3.0}}}}}));
    const std::string started =
        line({{"event", "package_started"}, {"node_id", "t:a"}, {"time_ms", 1100}});
    append(events, started.substr(0, 20)); // the writer is in the middle of the line
    require(monitor.update(), "complete lines are read");
    require(monitor.view().state == BuildRunState::Running, "a started build runs");
    require(monitor.view().packages.size() == 3 && monitor.view().total == 3, "three packages");
    require(monitor.view().packages[0].status == PackageRunStatus::Pending,
            "a partial line is not applied");
    append(events, started.substr(20));
    append(events, line({{"event", "package_finished"},
                         {"node_id", "t:a"},
                         {"seconds", 4},
                         {"sbu", 1.5},
                         {"peak_rss_kb", 2048},
                         {"time_ms", 1200}}));
    append(events, line({{"event", "package_failed"},
                         {"node_id", "t:b"},
                         {"log", "/l/b.log"},
                         {"seconds", 1},
                         {"time_ms", 1300}}));
    append(
        events,
        line({{"event", "finished"}, {"exit_code", 1}, {"status", "failed"}, {"time_ms", 1300}}));
    require(monitor.update(), "the rest is read");
    const alfs::runner::BuildView &view = monitor.view();
    require(view.state == BuildRunState::Failed, "a nonzero exit without stop is a failure");
    require(view.packages[0].status == PackageRunStatus::Done &&
                view.packages[0].sbu.value_or(0) == 1.5,
            "finished package and its SBU");
    require(view.packages[1].status == PackageRunStatus::Failed && view.failed_node == "t:b" &&
                view.failed_log == "/l/b.log",
            "failed package and its log");
    require(view.peak_rss_kb == 2048 && view.peak_node == "t:a", "peak memory");
    require(!monitor.update(), "nothing new");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the total of earlier package times a resumed run reports.
/// @throws std::runtime_error If the sum counts the wrong packages.
void test_earlier_build_seconds()
{
    const std::filesystem::path directory = scratch_directory("alfs-monitor-earlier");
    const std::filesystem::path events = directory / "events.jsonl";
    append(events, line({{"event", "build_started"},
                         {"time_ms", 1000},
                         {"nodes",
                          {{{"id", "t:a"}, {"name", "A"}, {"estimated_sbu", 1.0}},
                           {{"id", "t:b"}, {"name", "B"}, {"estimated_sbu", 1.0}},
                           {{"id", "t:c"}, {"name", "C"}, {"estimated_sbu", 1.0}}}}}));
    BuildMonitor monitor(events);
    static_cast<void>(monitor.update());
    require(alfs::runner::earlier_build_seconds(monitor.view()) == 0, "no earlier time yet");
    append(events, line({{"event", "package_skipped"},
                         {"node_id", "t:a"},
                         {"seconds", 100},
                         {"previous", true},
                         {"time_ms", 1100}}));
    append(events, line({{"event", "package_skipped"}, {"node_id", "t:b"}, {"time_ms", 1100}}));
    append(events, line({{"event", "package_finished"},
                         {"node_id", "t:c"},
                         {"seconds", 7},
                         {"time_ms", 1200}}));
    static_cast<void>(monitor.update());
    require(alfs::runner::earlier_build_seconds(monitor.view()) == 100,
            "only the earlier times of skipped packages count");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that the monitor starts over when a new build replaced the event file.
/// @throws std::runtime_error If the old view is kept.
void test_monitor_restarts_on_shorter_file()
{
    const std::filesystem::path directory = scratch_directory("alfs-monitor-restart");
    const std::filesystem::path events = directory / "events.jsonl";
    append(events, line({{"event", "started"}, {"pid", ::getpid()}, {"time_ms", 1}}) +
                       line({{"event", "build_started"},
                             {"nodes", {{{"id", "t:a"}, {"name", "A"}}}},
                             {"time_ms", 1}}));
    BuildMonitor monitor(events);
    require(monitor.update() && monitor.view().packages.size() == 1, "first build");
    std::filesystem::resize_file(events, 0); // a new build replaced the file
    append(
        events,
        line({{"event", "started"}, {"command", "build"}, {"pid", ::getpid()}, {"time_ms", 2000}}));
    require(monitor.update() && monitor.view().packages.empty() &&
                monitor.view().state == BuildRunState::Running,
            "a shorter file starts over");
    std::filesystem::remove_all(directory);
}

/// @brief A new event file renamed over the old one starts over even when it is longer,
/// and events with fields of the wrong type do not throw or stop later events.
/// @throws std::runtime_error If the view is wrong.
void test_monitor_replaced_file_and_bad_fields()
{
    const std::filesystem::path directory = scratch_directory("alfs-monitor-replaced");
    const std::filesystem::path events = directory / "events.jsonl";
    append(events, line({{"event", "started"}, {"pid", ::getpid()}, {"time_ms", 1}}) +
                       line({{"event", "build_started"},
                             {"nodes", {{{"id", "t:a"}, {"name", "A"}}}},
                             {"time_ms", 1}}));
    BuildMonitor monitor(events);
    require(monitor.update() && monitor.view().packages.size() == 1, "first build");
    const std::filesystem::path next = directory / "events.jsonl.new";
    append(next,
           line({{"event", "started"},
                 {"command", "build"},
                 {"pid", ::getpid()},
                 {"time_ms", 2000},
                 {"argv", {"alfs-builder", "build", "--rootfs", "/mnt/a-much-longer-path"}}}) +
               line({{"event", "build_started"},
                     {"nodes", {{{"id", "t:x"}, {"name", "X"}}, {{"id", "t:y"}, {"name", "Y"}}}},
                     {"time_ms", 2000}}));
    std::filesystem::rename(next, events); // longer than what was read: size alone misses it
    require(monitor.update() && monitor.view().packages.size() == 2 &&
                monitor.view().packages.front().id == "t:x" && monitor.view().started_ms == 2000 &&
                monitor.view().argv.size() == 4,
            "a file renamed in place starts over");

    BuildMonitor typed(directory / "unused.jsonl");
    bool threw = false;
    try
    {
        typed.apply({{"event", "started"}, {"pid", nullptr}, {"argv", {1, 2}}});
        typed.apply({{"event", "build_started"},
                     {"nodes", {42, {{"id", "t:ok"}, {"name", "OK"}}}},
                     {"time_ms", "late"}});
        typed.apply({{"event", "progress"}, {"done", "one"}});
    }
    catch (const std::exception &)
    {
        threw = true;
    }
    require(!threw, "fields of the wrong type do not throw");
    typed.apply({{"event", "build_started"}, {"nodes", {42, {{"id", "t:ok"}, {"name", "OK"}}}}});
    require(typed.view().packages.size() == 1 && typed.view().packages.front().id == "t:ok",
            "a node that is not an object is skipped");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the end states: stopped, succeeded, and a process that died without `finished`.
/// @throws std::runtime_error If a state is wrong.
void test_monitor_end_states()
{
    BuildMonitor stopped("/nonexistent/events.jsonl");
    stopped.apply({{"event", "started"}, {"pid", ::getpid()}});
    stopped.apply({{"event", "build_stopped"}, {"reason", "interrupted"}, {"node_id", "t:b"}});
    stopped.apply({{"event", "finished"}, {"exit_code", 1}});
    require(stopped.view().state == BuildRunState::Stopped && stopped.view().stop_node == "t:b",
            "an interrupted build is stopped, not failed");

    BuildMonitor succeeded("/nonexistent/events.jsonl");
    succeeded.apply({{"event", "started"}, {"pid", ::getpid()}});
    succeeded.apply({{"event", "finished"}, {"exit_code", 0}});
    require(succeeded.view().state == BuildRunState::Succeeded, "exit 0 succeeds");

    const pid_t child = ::fork();
    if (child == 0)
    {
        ::_exit(0);
    }
    ::waitpid(child, nullptr, 0);
    const std::filesystem::path directory = scratch_directory("alfs-monitor-dead");
    append(directory / "events.jsonl",
           line({{"event", "started"}, {"pid", child}, {"time_ms", 1}}) +
               line({{"event", "build_started"},
                     {"nodes", {{{"id", "t:a"}, {"name", "A"}}}},
                     {"time_ms", 1}}) +
               line({{"event", "package_started"}, {"node_id", "t:a"}, {"time_ms", 2}}));
    BuildMonitor gone(directory / "events.jsonl");
    static_cast<void>(gone.update());
    require(gone.view().state == BuildRunState::Interrupted,
            "a running build whose process is gone is interrupted");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the sentence the dashboard shows for a failed build.
/// @throws std::runtime_error If a sentence is wrong.
void test_failure_description()
{
    nlohmann::json nodes = nlohmann::json::array();
    for (const char *id : {"t:a", "t:b", "t:c"})
    {
        nodes.push_back({{"id", id}, {"name", id}});
    }
    BuildMonitor sources("/nonexistent/events.jsonl");
    sources.apply({{"event", "started"}, {"pid", ::getpid()}});
    sources.apply({{"event", "build_started"}, {"nodes", nodes}});
    sources.apply({{"event", "package_finished"}, {"node_id", "t:a"}});
    sources.apply({{"event", "package_failed"},
                   {"node_id", "t:b"},
                   {"phase", "sources"},
                   {"error", "No usable download for b.tar.gz"},
                   {"log", "/logs/t-b.log"}});
    sources.apply({{"event", "finished"}, {"exit_code", 1}});
    const alfs::runner::BuildView &view = sources.view();
    require(view.failed_node == "t:b" && view.failed_phase == "sources" &&
                view.failed_error == "No usable download for b.tar.gz" &&
                view.failed_log == "/logs/t-b.log",
            "a sources failure keeps its node, phase, reason, and log");
    require(alfs::runner::describe_build_failure(view) ==
                "Failed preparing sources for t:b (package 2/3)",
            "a sources failure names the package and its place in the plan");

    BuildMonitor command("/nonexistent/events.jsonl");
    command.apply({{"event", "started"}, {"pid", ::getpid()}});
    command.apply({{"event", "build_started"}, {"nodes", nodes}});
    command.apply({{"event", "package_failed"}, {"node_id", "t:c"}});
    require(alfs::runner::describe_build_failure(command.view()) == "t:c failed (package 3/3)",
            "a failed command names the package and its place in the plan");

    BuildMonitor early("/nonexistent/events.jsonl");
    early.apply({{"event", "started"}, {"pid", ::getpid()}});
    early.apply({{"event", "build_started"}, {"nodes", nodes}});
    early.apply({{"event", "message"}, {"level", "error"}, {"text", "disk full"}});
    require(alfs::runner::describe_build_failure(early.view()) ==
                "The build failed before its first package: disk full",
            "a failure without packages says so and adds the error");
    early.apply({{"event", "package_finished"}, {"node_id", "t:a"}});
    require(alfs::runner::describe_build_failure(early.view()) ==
                "The build failed after 1 of 3 packages: disk full",
            "a failure between packages counts the finished ones");
}

/// @brief Evaluates the pre-flight and names its first blocking check.
/// @param inputs Pre-flight inputs.
/// @return Label of the blocking check, or empty when nothing blocks.
/// @throws None.
std::string blocking_label(const alfs::tui::PreflightInputs &inputs)
{
    const std::optional<alfs::tui::PreflightCheck> blocking =
        alfs::tui::first_blocking_check(alfs::tui::evaluate_preflight(inputs));
    return blocking ? blocking->label : std::string{};
}

/// @brief Checks the pre-flight levels.
/// @throws std::runtime_error If a level is wrong.
void test_preflight_levels()
{
    alfs::tui::PreflightInputs inputs;
    inputs.plan.state = alfs::core::PlanState::Fresh;
    inputs.plan.node_count = 3;
    inputs.free_bytes = 100ULL << 30U;
    inputs.needed_mb = 1024.0;
    inputs.sources_total = 4;
    inputs.doctor.finished = true;
    std::vector<alfs::tui::PreflightCheck> checks = alfs::tui::evaluate_preflight(inputs);
    require(!alfs::tui::first_blocking_check(checks) && alfs::tui::warning_count(checks) == 0,
            "all good");

    inputs.plan.state = alfs::core::PlanState::Stale;
    inputs.sources_missing = 2;
    inputs.free_bytes = 512ULL << 20U;
    checks = alfs::tui::evaluate_preflight(inputs);
    require(!alfs::tui::first_blocking_check(checks) && alfs::tui::warning_count(checks) == 3,
            "stale plan, low disk, and missing sources are warnings");

    inputs.doctor.failed = 1;
    inputs.doctor.failed_labels = {"bwrap"};
    require(blocking_label(inputs) == "Host tools", "a failed doctor check blocks");
    inputs.skip_tool_check = true;
    require(!alfs::tui::first_blocking_check(alfs::tui::evaluate_preflight(inputs)),
            "--skip-tool-check turns it into a warning");

    inputs.root_password_problem = "no root password";
    require(blocking_label(inputs) == "Root password",
            "a base system without root password blocks");
    inputs.root_password_problem.clear();

    inputs.running_pid = 42;
    require(blocking_label(inputs) == "Other build", "a running build blocks");
    inputs.running_pid.reset();
    inputs.plan.state = alfs::core::PlanState::Missing;
    require(blocking_label(inputs) == "Build plan", "a missing plan blocks first");

    alfs::tui::PreflightInputs dry;
    dry.plan.state = alfs::core::PlanState::Fresh;
    dry.dry_run = true;
    dry.root_password_problem = "no root password";
    checks = alfs::tui::evaluate_preflight(dry);
    require(alfs::tui::warning_count(checks) == 1, "a dry run only warns about the root password");
    require(
        std::ranges::none_of(
            checks, [](const alfs::tui::PreflightCheck &check)
            { return check.level == CheckLevel::Pending || check.level == CheckLevel::Blocking; }),
        "a dry run needs no doctor, disk, or sources");
}

/// @brief Checks the `doctor` arguments of the pre-flight: the `ia32` checks join doctor's
///        default features for a plan of 32-bit x86 programs only.
/// @throws std::runtime_error If the arguments are wrong.
void test_preflight_doctor_arguments()
{
    const std::vector<std::string> plain = {"doctor"};
    require(alfs::tui::preflight_doctor_arguments("x86_64") == plain,
            "an x86_64 plan gets the plain doctor run");
    require(alfs::tui::preflight_doctor_arguments("") == plain,
            "an unreadable plan gets the plain doctor run");
    const std::vector<std::string> ia32 = {"doctor",    "--feature", "core",
                                           "--feature", "overlay",   "--feature",
                                           "fetch",     "--feature", "ia32"};
    for (const char *arch : {"i686", "i586"})
    {
        const bool runs_ia32 =
            alfs::runner::target_abi_for_arch(arch) == alfs::runner::TargetAbi::Ia32;
        require(alfs::tui::preflight_doctor_arguments(arch) == (runs_ia32 ? ia32 : plain),
                std::string(arch) + " adds the ia32 checks to the default features when "
                                    "alfs-builder runs 32-bit chroot steps");
    }
}

/// @brief Checks the plan helpers of the pre-flight and the picker.
/// @throws std::runtime_error If a result is wrong.
void test_plan_helpers()
{
    const std::filesystem::path directory = scratch_directory("alfs-preflight-plan");
    alfs::core::BuildPlan plan = make_plan({"t:a", "t:b", "t:c"});
    plan.nodes.at("t:a").artifacts.push_back({.url = "u", .filename = "a.tar.xz"});
    plan.nodes.at("t:b").artifacts.push_back({.url = "u", .filename = "b.tar.xz"});
    plan.nodes.at("t:c").artifacts.push_back({.url = "u", .filename = "a.tar.xz"});
    std::filesystem::create_directories(directory / "sources");
    append(directory / "sources" / "a.tar.xz", "x");
    const auto [total, missing] =
        alfs::tui::count_missing_sources(plan, {directory / "sources", directory / "none"});
    require(total == 2 && missing == 1, "distinct sources, one present");

    require(alfs::tui::remaining_disk_mb(plan, nullptr) == 30.0, "nothing built yet");
    const nlohmann::json checkpoint = {{"t:a", {{"status", "completed"}}},
                                       {"t:b", {{"status", "failed"}}}};
    require(alfs::tui::remaining_disk_mb(plan, checkpoint) == 20.0, "completed packages count 0");

    const std::vector<alfs::tui::PlanNodeChoice> nodes = {{.id = "lfs:gcc", .name = "GCC-14"},
                                                          {.id = "lfs:glibc", .name = "Glibc"},
                                                          {.id = "blfs:wget", .name = "Wget"}};
    require(alfs::tui::filter_plan_nodes(nodes, "").size() == 3, "an empty filter keeps all");
    require(alfs::tui::filter_plan_nodes(nodes, "GL").size() == 1, "case-insensitive ID match");
    require(alfs::tui::filter_plan_nodes(nodes, "gcc-14").front().id == "lfs:gcc", "name match");
    require(alfs::tui::free_space_for(directory / "not" / "yet").has_value(),
            "free space of a path that does not exist yet comes from its parent");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the command line of Resume and Retry.
/// @throws std::runtime_error If the arguments are wrong.
void test_resume_arguments()
{
    const std::vector<std::string> argv = {
        "/bin/alfs-builder", "--events", "/l/events.jsonl", "--verbose", "build", "--jobs", "4",
        "--break-at",        "t:c",      "--rootfs=/r"};
    const std::vector<std::string> expected = {"--verbose", "build", "--resume",
                                               "--jobs",    "4",     "--rootfs=/r"};
    require(alfs::tui::resume_arguments(argv) == expected,
            "--events and --break-at are dropped and --resume follows build");
    const std::vector<std::string> already = {"alfs-builder", "build", "--resume"};
    require(alfs::tui::resume_arguments(already) == std::vector<std::string>{"build", "--resume"},
            "--resume is not doubled");
    require(alfs::tui::resume_arguments({"alfs-builder", "doctor"}).empty(), "not a build");
}

/// @brief Checks that the lock holder of a rootfs is found and released.
/// @throws std::runtime_error If the holder is wrong.
void test_lock_holder()
{
    const std::filesystem::path rootfs = scratch_directory("alfs-lock-holder");
    require(!alfs::runner::target_lock_holder(rootfs), "no lock yet");
    {
        const alfs::runner::TargetLock lock(rootfs);
        // A build step could write any pid into the target: it must not count.
        std::filesystem::create_directories(rootfs / "var/lib/alfs");
        std::ofstream(rootfs / "var/lib/alfs/lock") << "1\n";
        const pid_t child = ::fork(); // flock is per open file: probe from another process
        if (child == 0)
        {
            const std::optional<pid_t> holder = alfs::runner::target_lock_holder(rootfs);
            ::_exit(holder && *holder == ::getppid() ? 0 : 1);
        }
        int status = 0;
        ::waitpid(child, &status, 0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the holder's pid is reported");
    }
    require(!alfs::runner::target_lock_holder(rootfs), "released with the lock");
    std::filesystem::remove_all(rootfs);
}

/// @brief Checks the mountinfo and /proc/locks parsers behind target_lock_holder() with the
///        devices of a btrfs subvolume, which the test hosts do not have.
/// @throws std::runtime_error If a result is wrong.
void test_lock_holder_parsers()
{
    using alfs::runner::flock_holder;
    using alfs::runner::mount_device;
    // stat() in a btrfs subvolume reports its own device (0:52 here), while mountinfo and
    // /proc/locks name the superblock's (0:34, printed in hex by /proc/locks: 00:22).
    const std::string mountinfo =
        "22 1 8:2 / / rw,relatime - ext4 /dev/sda2 rw\n"
        "95 22 0:34 /@lfs /mnt/lfs rw,relatime - btrfs /dev/sdb1 rw,subvol=/@lfs\n";
    require(mount_device(mountinfo, "95") == ::makedev(0, 34) &&
                mount_device(mountinfo, "22") == ::makedev(8, 2),
            "mountinfo gives the superblock device of a mount");
    require(!mount_device(mountinfo, "9") && !mount_device("95 22 0x:34 / /mnt\n", "95") &&
                !mount_device("95 22 34 / /mnt\n", "95"),
            "an unknown mount or a malformed device gives none");
    const std::string locks = "1: FLOCK  ADVISORY  WRITE 4321 00:22:256 0 EOF\n"
                              "1: -> FLOCK  ADVISORY  WRITE 999 00:22:256 0 EOF\n"
                              "2: FLOCK  ADVISORY  READ 777 00:22:300 0 EOF\n"
                              "3: POSIX  ADVISORY  WRITE 555 08:02:131 0 EOF\n"
                              "4: FLOCK  ADVISORY  WRITE 1234 08:02:131 0 EOF\n";
    require(flock_holder(locks, {::makedev(0, 52), ::makedev(0, 34)}, 256) == 4321,
            "the superblock device of a btrfs subvolume finds the holder");
    require(flock_holder(locks, {::makedev(0, 52)}, 256) == 0,
            "the subvolume's own device alone does not");
    require(flock_holder(locks, {::makedev(8, 2)}, 131) == 1234,
            "a POSIX lock and a waiting request do not count");
    require(flock_holder(locks, {::makedev(0, 34)}, 300) == 0, "a shared lock does not count");
}

/// @brief Readers share the target lock with each other but never with a writer, and a
/// shared lock creates no lock file.
/// @throws std::runtime_error If a conflicting lock is granted.
void test_shared_lock()
{
    using alfs::runner::TargetLock;
    using alfs::runner::TargetLockMode;
    const std::filesystem::path rootfs = scratch_directory("alfs-shared-lock");
    const auto refused = [&](TargetLockMode mode)
    {
        try
        {
            const TargetLock lock(rootfs, mode);
        }
        catch (const std::runtime_error &)
        {
            return true;
        }
        return false;
    };
    {
        const TargetLock reader(rootfs, TargetLockMode::Shared);
        require(!std::filesystem::exists(rootfs / "var"),
                "a shared lock creates no state directory");
    }
    {
        const TargetLock writer(rootfs); // flock conflicts between open files, in one process too
        require(refused(TargetLockMode::Shared), "a reader waits for a running build");
    }
    {
        const TargetLock reader(rootfs, TargetLockMode::Shared);
        require(!refused(TargetLockMode::Shared), "readers share the lock");
        require(refused(TargetLockMode::Exclusive), "a build waits for a reader");
    }
    std::filesystem::remove_all(rootfs);
}

/// @brief Checks that a detached process outlives nothing it should not and writes its output.
/// @throws std::runtime_error If the process does not run as expected.
void test_detached_process()
{
    const std::filesystem::path directory = scratch_directory("alfs-detached");
    const std::filesystem::path output = directory / "out.log";
    const pid_t pid = alfs::runner::start_detached(
        {"/bin/sh", "-c", "echo session $(ps -o sid= -p $$ | tr -d ' ') $$; sleep 0.3"}, output);
    require(pid > 0 && alfs::runner::process_alive(pid), "the process runs");
    require(::getpgid(pid) == pid, "it leads its own process group");
    for (int attempt = 0; attempt < 50 && alfs::runner::process_alive(pid); ++attempt)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    require(!alfs::runner::process_alive(pid), "it ends and is reaped by init");
    std::ifstream input(output);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    require(text == "session " + std::to_string(pid) + " " + std::to_string(pid) + "\n",
            "it is a session leader and its output is in the file: " + text);
    bool threw = false;
    try
    {
        static_cast<void>(alfs::runner::start_detached({"/nonexistent/program"}, output));
    }
    catch (const std::exception &)
    {
        threw = true;
    }
    require(threw, "an exec failure is reported");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the build events of a dry run through `alfs-builder --events`.
/// @throws std::runtime_error If an event or field is missing.
void test_build_event_schema()
{
    const std::filesystem::path directory = scratch_directory("alfs-build-events");
    alfs::core::save_build_plan(make_plan({"t:a", "t:b", "t:c"}), directory / "plan");
    const std::string command = "cd '" + directory.string() +
                                "' && '" ALFS_BUILDER_PATH
                                "' --events events.jsonl build --plan plan --dry-run"
                                " --rootfs rootfs --break-at t:c > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command.c_str()) == 0, "the dry run succeeds");
    const std::vector<nlohmann::json> events = read_events(directory / "events.jsonl");
    const nlohmann::json started = first_event(events, "build_started");
    require(started.is_object() && started.value("dry_run", false) &&
                started["nodes"].size() == 3 && started["nodes"][0].value("id", "") == "t:a" &&
                started.contains("estimated_disk_mb") && started.contains("log_dir"),
            "build_started lists the nodes");
    const nlohmann::json package = first_event(events, "package_started");
    require(package.value("node_id", "") == "t:a" && package.contains("estimated_sbu"),
            "package_started");
    const nlohmann::json finished = first_event(events, "package_finished");
    require(finished.value("node_id", "") == "t:a" && finished.contains("seconds"),
            "package_finished");
    const nlohmann::json progress = first_event(events, "progress");
    require(progress.value("total", 0) == 3 && progress.contains("done"), "progress");
    const nlohmann::json stopped = first_event(events, "build_stopped");
    require(stopped.value("reason", "") == "break-at" && stopped.value("node_id", "") == "t:c",
            "build_stopped at the breakpoint");

    BuildMonitor monitor(directory / "events.jsonl");
    static_cast<void>(monitor.update());
    require(monitor.view().state == BuildRunState::Stopped && monitor.view().dry_run &&
                monitor.view().packages[1].status == PackageRunStatus::Done &&
                monitor.view().packages[2].status == PackageRunStatus::Pending,
            "the monitor replays the dry run");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that a stop-after-package request ends the run before the next package.
/// @throws std::runtime_error If the run does not stop there.
void test_stop_after_package()
{
    const std::filesystem::path directory = scratch_directory("alfs-stop-after");
    alfs::runner::EventStream::process().open((directory / "events.jsonl").string());
    alfs::runner::BuildOptions options;
    options.rootfs_dir = directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = directory / "logs";
    options.output_file = directory / "rootfs.tar.zst";
    options.dry_run = true;
    alfs::runner::reset_build_control();
    alfs::runner::request_stop_after_package();
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        alfs::runner::Executor executor(options);
        succeeded = executor.execute_plan(make_plan({"t:a", "t:b", "t:c"}));
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    alfs::runner::reset_build_control();
    require(succeeded, "stopping after a package is not a failure");
    const std::vector<nlohmann::json> events = read_events(directory / "events.jsonl");
    const nlohmann::json stopped = first_event(events, "build_stopped");
    require(stopped.value("reason", "") == "stop-after-package" &&
                stopped.value("node_id", "") == "t:b",
            "the run stops before the second package");
    require(std::ranges::count_if(events, [](const nlohmann::json &event)
                                  { return event.value("event", "") == "package_finished"; }) == 1,
            "only the first package ran");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the `build` entry of the command catalog and `OptionValues::given`.
/// @throws std::runtime_error If the spec is wrong.
void test_build_spec()
{
    const alfs::core::CommandSpec &spec = alfs::core::build_command_spec();
    require(spec.name == "build", "build spec");
    const auto break_at =
        std::ranges::find(spec.options, "break-at", &alfs::core::OptionSpec::name);
    require(break_at != spec.options.end() && break_at->picker == alfs::core::kPlanNodePicker,
            "--break-at picks a plan node");
    const auto catalog = alfs::core::command_catalog();
    require(std::ranges::any_of(catalog, [](const alfs::core::CommandSpec *entry)
                                { return entry->name == "build"; }),
            "build is in the menu");

    alfs::core::OptionValues values = alfs::core::OptionValues::defaults_of(spec);
    values.set("jobs", {"3"});
    require(!values.given("jobs"), "set() is not a command-line value");
    values.set_given("jobs", {"5"});
    require(values.given("jobs"), "set_given() is");
}
} // namespace

/// @brief Runs the build monitor, pre-flight, and build control tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("monitor_replays_event_file", test_monitor_replays_event_file);
    cases.run("monitor_restarts_on_shorter_file", test_monitor_restarts_on_shorter_file);
    cases.run("monitor_replaced_file_and_bad_fields", test_monitor_replaced_file_and_bad_fields);
    cases.run("earlier_build_seconds", test_earlier_build_seconds);
    cases.run("monitor_end_states", test_monitor_end_states);
    cases.run("failure_description", test_failure_description);
    cases.run("preflight_levels", test_preflight_levels);
    cases.run("preflight_doctor_arguments", test_preflight_doctor_arguments);
    cases.run("plan_helpers", test_plan_helpers);
    cases.run("resume_arguments", test_resume_arguments);
    cases.run("lock_holder", test_lock_holder);
    cases.run("lock_holder_parsers", test_lock_holder_parsers);
    cases.run("shared_lock", test_shared_lock);
    cases.run("detached_process", test_detached_process);
    cases.run("build_event_schema", test_build_event_schema);
    cases.run("stop_after_package", test_stop_after_package);
    cases.run("build_spec", test_build_spec);
    return cases.finish();
}
