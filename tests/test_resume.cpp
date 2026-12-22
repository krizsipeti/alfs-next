#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Version.hpp"
#include "alfs/runner/BuildMonitor.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/ReportJson.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
using alfs::test::require;

/// @brief Removes temporary build directories when a test finishes.
struct TemporaryDirectory
{
    std::filesystem::path path;

    /// @brief Creates a unique temporary directory for the tests.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-resume");
        std::filesystem::create_directories(path);
    }

    /// @brief Removes the temporary test directory without throwing.
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

/// @brief Creates a valid minimal build plan from package test entries.
///
/// @param entries Pairs of package identifiers and build commands.
/// @return A minimal build plan in the supplied order.
alfs::core::BuildPlan make_plan(const std::vector<std::pair<std::string, std::string>> &entries)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    for (const auto &[node_id, command] : entries)
    {
        alfs::core::PackageNode node;
        node.node_id = node_id;
        node.name = node_id;
        node.context = alfs::core::ExecContext::HostCrossUser;
        node.steps.push_back({alfs::core::CommandRole::Build, {command}, false});
        plan.execution_order.push_back(node_id);
        plan.nodes.emplace(node_id, std::move(node));
    }
    return plan;
}

/// @brief Configures build options to use an isolated test directory.
///
/// @param directory Directory reserved for the test.
/// @return Options containing isolated rootfs, sources, log, and output paths.
alfs::runner::BuildOptions make_options(const std::filesystem::path &directory)
{
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = directory / "logs";
    options.output_file = directory / "rootfs.tar.zst";
    std::filesystem::create_directories(options.rootfs_dir);
    test_helpers::prepare_chroot_bash(options.rootfs_dir);
    return options;
}

/// @brief Executes a plan and returns its captured standard output.
///
/// @param options Execution and resume settings.
/// @param plan Build plan to execute.
/// @return Success status and captured build output.
/// @throws std::runtime_error If the executor encounters an invalid plan or checkpoint.
std::pair<bool, std::string> run_build(const alfs::runner::BuildOptions &options,
                                       const alfs::core::BuildPlan &plan)
{
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        alfs::runner::Executor executor(options);
        succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    return {succeeded, captured.str()};
}

/// @brief Confirms that output contains the requested package status.
///
/// @param output Standard output captured from the executor.
/// @param status Expected status, such as SKIP or REBUILD.
/// @param node_id Package identifier.
/// @throws std::runtime_error If the expected status line is missing.
void require_status(const std::string &output, const std::string &status,
                    const std::string &node_id)
{
    const std::string spacing = status == "SKIP" ? "  " : " ";
    require(output.find("[" + status + "]" + spacing + node_id) != std::string::npos,
            "Expected " + status + " for " + node_id);
}

/// @brief Checks stable hashes and skipping unchanged nodes in a regenerated plan.
void test_regenerated_plan_skips_unchanged_nodes()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:first", "printf first >> \"$LFS/build-log\""},
                           {"test:second", "printf second >> \"$LFS/build-log\""}});
    const auto plan_directory = temporary.path / "build-plan";
    alfs::core::save_build_plan(plan, plan_directory);
    const std::string first_hash = plan.nodes.at("test:first").compute_node_hash();
    alfs::core::save_build_plan(plan, plan_directory);
    auto regenerated = alfs::core::load_build_plan(plan_directory);
    require(std::filesystem::is_regular_file(plan_directory / "manifest.json"),
            "Plan output should contain a manifest");
    require(std::filesystem::is_regular_file(plan_directory / "nodes" / "0001-test-first.json"),
            "Plan output should contain numbered node files");
    nlohmann::json manifest;
    {
        std::ifstream manifest_file(plan_directory / "manifest.json");
        manifest_file >> manifest;
    }
    require(manifest["node_ids"] == nlohmann::json::array({"test:first", "test:second"}) &&
                manifest["init_system"] == "systemd" && manifest["target_arch"] == "x86_64" &&
                manifest["host_requirements_script"] == regenerated.host_requirements_script &&
                manifest["tool_version"] == std::string(alfs::core::tool_version()),
            "Plan manifest should retain ordered ids and global build metadata");
    require(regenerated.nodes.at("test:first").compute_node_hash() == first_hash,
            "Re-saving a plan should preserve package hashes");

    const auto initial = run_build(options, regenerated);
    require(initial.first, "Initial build should succeed");
    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    require(checkpoint["packages"]["test:first"]["status"] == "completed" &&
                checkpoint["packages"]["test:first"]["node_hash"].is_string() &&
                checkpoint["packages"]["test:first"]["run_tests"] == false,
            "Checkpoint should retain per-node status, hash, and test setting");
    options.resume = true;
    const auto resumed = run_build(options, alfs::core::load_build_plan(plan_directory));
    require(resumed.first, "Unchanged regenerated plan should resume");
    require_status(resumed.second, "SKIP", "test:first");
    require_status(resumed.second, "SKIP", "test:second");
}

/// @brief Checks that a plan file the disk cannot take is an error, not a truncated file.
void test_plan_write_failure_reported()
{
    const TemporaryDirectory temporary;
    const auto plan_directory = temporary.path / "build-plan";
    std::filesystem::create_directories(plan_directory);
    // A small manifest stays in the stream's buffer until the file is closed:
    // the full disk must be noticed there too.
    std::filesystem::create_symlink("/dev/full", plan_directory / "manifest.json");
    bool failed = false;
    try
    {
        alfs::core::save_build_plan(alfs::core::BuildPlan{}, plan_directory);
    }
    catch (const std::runtime_error &)
    {
        failed = true;
    }
    require(failed, "A plan file that cannot be written must fail the save");
}

/// @brief Checks rebuilding a changed package and inserting a new plan node.
void test_changed_and_inserted_nodes_rebuild_correctly()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto original = make_plan({{"test:first", "printf first >> \"$LFS/build-log\""},
                               {"test:consumer", "printf consumer >> \"$LFS/build-log\""},
                               {"test:last", "printf last >> \"$LFS/build-log\""}});
    original.nodes.at("test:consumer").resolved_dependencies = {"test:first"};
    original.nodes.at("test:last").resolved_dependencies = {"test:consumer"};
    require(run_build(options, original).first, "Initial dependency build should succeed");
    options.resume = true;

    auto changed = original;
    changed.nodes.at("test:consumer").steps[0].commands[0] =
        "printf changed-consumer >> \"$LFS/build-log\"";
    const auto changed_result = run_build(options, changed);
    require(changed_result.first, "Changed package should rebuild successfully");
    require_status(changed_result.second, "SKIP", "test:first");
    require_status(changed_result.second, "REBUILD", "test:consumer");
    require_status(changed_result.second, "REBUILD", "test:last");

    auto inserted = make_plan({{"test:first", "printf first >> \"$LFS/build-log\""},
                               {"test:inserted", "printf inserted >> \"$LFS/build-log\""},
                               {"test:consumer", "printf changed-consumer >> \"$LFS/build-log\""},
                               {"test:last", "printf last >> \"$LFS/build-log\""}});
    inserted.nodes.at("test:inserted").resolved_dependencies = {"test:first"};
    inserted.nodes.at("test:consumer").resolved_dependencies = {"test:inserted"};
    inserted.nodes.at("test:last").resolved_dependencies = {"test:consumer"};
    const auto inserted_result = run_build(options, inserted);
    require(inserted_result.first, "Plan with inserted package should build");
    require_status(inserted_result.second, "SKIP", "test:first");
    require_status(inserted_result.second, "BUILD", "test:inserted");
    require_status(inserted_result.second, "REBUILD", "test:consumer");
    require_status(inserted_result.second, "REBUILD", "test:last");
}

/// @brief Checks that dependency cascading is enabled by default and can be disabled.
void test_cascade_can_be_disabled()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:first", "printf first >> \"$LFS/build-log\""},
                           {"test:second", "printf second >> \"$LFS/build-log\""},
                           {"test:third", "printf third >> \"$LFS/build-log\""}});
    plan.nodes.at("test:second").resolved_dependencies = {"test:first"};
    plan.nodes.at("test:third").resolved_dependencies = {"test:second"};
    require(run_build(options, plan).first, "Initial cascade test build should succeed");
    options.resume = true;

    auto changed = plan;
    changed.nodes.at("test:first").steps[0].commands[0] =
        "printf changed-first >> \"$LFS/build-log\"";
    options.cascade_rebuild = false;
    const auto uncascaded = run_build(options, changed);
    require(uncascaded.first, "Build without dependency cascade should succeed");
    require_status(uncascaded.second, "REBUILD", "test:first");
    require_status(uncascaded.second, "SKIP", "test:second");
    require_status(uncascaded.second, "SKIP", "test:third");

    const auto restored = run_build(options, plan);
    require(restored.first, "Restoring the original node should succeed");
    require_status(restored.second, "REBUILD", "test:first");

    options.cascade_rebuild = true;
    const auto cascaded = run_build(options, changed);
    require(cascaded.first, "Build with dependency cascade should succeed");
    require_status(cascaded.second, "REBUILD", "test:first");
    require_status(cascaded.second, "REBUILD", "test:second");
    require_status(cascaded.second, "REBUILD", "test:third");
}

/// @brief Ensures a skipped node never prepares an absent source during resume.
///
/// @throws std::runtime_error If the unchanged package is not skipped or later work fails.
void test_resume_skips_missing_source_artifacts()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    options.cache_dir = temporary.path / "source-cache";
    const std::filesystem::path source_fixture = temporary.path / "resume-source.txt";
    {
        std::ofstream source(source_fixture);
        source << "resume source\n";
    }

    auto plan = make_plan({{"test:source-owner", "test -f \"$LFS/sources/resume-source.txt\""},
                           {"test:changed-package", "touch \"$LFS/changed-package-ran\""}});
    plan.nodes.at("test:source-owner")
        .artifacts.push_back(
            {"file://" + source_fixture.string(), "resume-source.txt", "", "", false});
    require(run_build(options, plan).first, "The initial source-owner build should succeed");

    options.resume = true;
    std::filesystem::remove(options.sources_dir / "resume-source.txt");
    std::filesystem::remove(options.cache_dir / "resume-source.txt");
    std::filesystem::remove(source_fixture);
    plan.nodes.at("test:changed-package").steps[0].commands[0] =
        "touch \"$LFS/changed-package-ran-again\"";

    const auto resumed = run_build(options, plan);
    require(resumed.first, "Resume should proceed without the skipped node's source");
    require_status(resumed.second, "SKIP", "test:source-owner");
    require_status(resumed.second, "REBUILD", "test:changed-package");
    require(resumed.second.find("[FETCH]") == std::string::npos &&
                resumed.second.find("[CACHE]") == std::string::npos,
            "Resume should not fetch or copy artifacts for a skipped node");
    require(!std::filesystem::exists(options.sources_dir / "resume-source.txt") &&
                !std::filesystem::exists(options.cache_dir / "resume-source.txt"),
            "Skipped-node source and cache entries should remain absent");
}

/// @brief Checks that enabling package tests causes the package to run again.
void test_enabling_tests_rebuilds_completed_node()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:tests", "touch \"$LFS/test-suite-ran\""}});
    auto &node = plan.nodes.at("test:tests");
    node.steps.clear();
    node.steps.push_back({alfs::core::CommandRole::Test, {"touch \"$LFS/test-suite-ran\""}, false});
    require(run_build(options, plan).first, "Build with tests disabled should succeed");
    require(!std::filesystem::exists(options.rootfs_dir / "test-suite-ran"),
            "Test commands should remain disabled by default");

    options.resume = true;
    options.run_tests = true;
    const auto resumed = run_build(options, plan);
    require(resumed.first, "Enabling package tests should resume successfully");
    require_status(resumed.second, "REBUILD", "test:tests");
    require(std::filesystem::exists(options.rootfs_dir / "test-suite-ran"),
            "Enabling tests should execute the package test command");
}

/// @brief Checks retry behavior beginning at a failed grouped-recipe subpackage.
void test_grouped_recipe_retries_failed_suffix()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    std::ofstream fail_marker(options.rootfs_dir / "fail-once");
    fail_marker << "fail exactly once\n";
    fail_marker.close();

    auto plan = make_plan({{"test:group", "printf unused >> \"$LFS/build-log\""}});
    auto &group = plan.nodes.at("test:group");
    group.steps.clear();
    group.steps.push_back({alfs::core::CommandRole::Build,
                           {"export ALFS_FROM_ONE=kept; printf one >> \"$LFS/build-log\""},
                           false,
                           "package:one"});
    group.steps.push_back({alfs::core::CommandRole::Build,
                           {"if [ -e \"$LFS/fail-once\" ]; then rm \"$LFS/fail-once\"; exit 1; fi; "
                            "printf \"two:$ALFS_FROM_ONE\" >> \"$LFS/build-log\""},
                           false,
                           "package:two"});
    group.steps.push_back({alfs::core::CommandRole::Build,
                           {"printf three >> \"$LFS/build-log\""},
                           false,
                           "package:three"});

    require(!run_build(options, plan).first,
            "Initial grouped recipe should stop at the deliberate failure");
    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    require(checkpoint["packages"]["test:group"]["subpackages"]["package:one"]["status"] ==
                    "completed" &&
                checkpoint["packages"]["test:group"]["subpackages"]["package:two"]["status"] ==
                    "failed",
            "Grouped recipe checkpoint should retain per-subpackage hashes and statuses");
    options.resume = true;
    const auto resumed = run_build(options, plan);
    require(resumed.first, "Grouped recipe should resume successfully");
    require(resumed.second.find("[SKIP]  test:group/package:one") != std::string::npos,
            "Completed grouped subpackages should be skipped");
    require(resumed.second.find("[SKIP]  test:group/package:two") == std::string::npos,
            "Failed grouped subpackages must be retried");
    require(resumed.second.find("[SKIP]  test:group/package:three") == std::string::npos,
            "Subpackages after the failed one must be rebuilt");
    {
        std::ifstream log(options.rootfs_dir / "build-log");
        const std::string text((std::istreambuf_iterator<char>(log)), {});
        require(text.find("two:kept") != std::string::npos,
                "A resumed unit still sees what a skipped earlier unit exported");
    }

    // A cascade rebuild of a completed grouped recipe must re-run download/setup units too.
    auto cascade_plan = make_plan({{"test:dep", "printf dep-v1 >> \"$LFS/build-log\""},
                                   {"test:grouped-dep", "printf unused >> \"$LFS/build-log\""}});
    auto &grouped_dep = cascade_plan.nodes.at("test:grouped-dep");
    grouped_dep.resolved_dependencies = {"test:dep"};
    grouped_dep.steps = {
        {alfs::core::CommandRole::Build, {"printf dl: >> \"$LFS/build-log\""}, false, "download:0"},
        {alfs::core::CommandRole::Build, {"printf su: >> \"$LFS/build-log\""}, false, "setup:0"},
        {alfs::core::CommandRole::Build,
         {"printf pkg >> \"$LFS/build-log\""},
         false,
         "package:one"}};

    const TemporaryDirectory cascade_temp;
    auto cascade_opts = make_options(cascade_temp.path);
    require(run_build(cascade_opts, cascade_plan).first,
            "Initial grouped cascade plan should pass");
    cascade_plan.nodes["test:dep"].steps.front().commands.front() =
        "printf dep-v2 >> \"$LFS/build-log\"";
    cascade_opts.resume = true;
    const auto rebuilt = run_build(cascade_opts, cascade_plan);
    require(rebuilt.first, "Cascade rebuild of grouped recipe should succeed");
    require(rebuilt.second.find("[SKIP]  test:grouped-dep/download:0") == std::string::npos &&
                rebuilt.second.find("[SKIP]  test:grouped-dep/setup:0") == std::string::npos,
            "Cascade rebuild must re-run download and setup units of a grouped recipe");
}

/// @brief Stops before a selected node and resumes the remaining plan later.
void test_breakpoint_resumes_from_checkpoint()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    const auto plan = make_plan({{"test:first", "printf first >> \"$LFS/build-log\""},
                                 {"test:second", "printf second >> \"$LFS/build-log\""},
                                 {"test:third", "printf third >> \"$LFS/build-log\""}});

    options.break_at = "test:missing";
    bool unknown_breakpoint_threw = false;
    try
    {
        alfs::runner::Executor executor(options);
        (void)executor.execute_plan(plan);
    }
    catch (const std::runtime_error &)
    {
        unknown_breakpoint_threw = true;
    }
    require(unknown_breakpoint_threw, "An unknown breakpoint node should throw std::runtime_error");
    require(!std::filesystem::exists(options.log_dir),
            "An unknown breakpoint should be rejected before build setup");

    options.break_at = "test:second";
    options.dry_run = true;
    const auto dry_run = run_build(options, plan);
    require(dry_run.first && dry_run.second.find("[DRY-RUN BREAK] Stopping before test:second\n") !=
                                 std::string::npos,
            "Dry-run should stop and identify the selected breakpoint");

    options.dry_run = false;
    const auto interrupted = run_build(options, plan);
    require(interrupted.first, "Stopping at a breakpoint should exit cleanly");
    require(interrupted.second.find("[BREAK] Stopping before test:second as requested\n") !=
                std::string::npos,
            "Breakpoint should print the requested stop message");
    std::ifstream build_log(options.rootfs_dir / "build-log");
    std::string first_run;
    build_log >> first_run;
    require(first_run == "first", "Only the package before the breakpoint should execute");
    require(!std::filesystem::exists(options.output_file),
            "Breakpoint should skip creating the final rootfs archive");

    options.resume = true;
    options.break_at.clear();
    const auto resumed = run_build(options, plan);
    require(resumed.first, "Resuming from a breakpoint should complete successfully");
    require_status(resumed.second, "SKIP", "test:first");
    require_status(resumed.second, "BUILD", "test:second");
    require_status(resumed.second, "BUILD", "test:third");
    std::ifstream completed_log(options.rootfs_dir / "build-log");
    std::string completed;
    completed_log >> completed;
    require(completed == "firstsecondthird",
            "Resume should preserve the first node and execute the remaining nodes");
    require(std::filesystem::is_regular_file(options.output_file),
            "Completed resume should generate the final rootfs archive");
}

/// @brief Reads the first event of a type from an event file.
///
/// @param path Event file.
/// @param type Event type.
/// @return The event, or null.
/// @throws nlohmann::json::parse_error If a line is not JSON.
nlohmann::json first_event(const std::filesystem::path &path, const std::string &type)
{
    std::ifstream input(path);
    for (std::string text; std::getline(input, text);)
    {
        nlohmann::json event = nlohmann::json::parse(text);
        if (event.value("event", "") == type)
        {
            return event;
        }
    }
    return nullptr;
}

/// @brief Checks that a resumed run reports the earlier measurements of the nodes it skips.
/// @throws std::runtime_error If a skipped node loses its time or log.
void test_skipped_nodes_keep_earlier_metrics()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    const auto plan = make_plan({{"test:first", "true"}, {"test:second", "true"}});
    alfs::runner::EventStream &events = alfs::runner::EventStream::process();
    events.open((temporary.path / "first.jsonl").string());
    require(run_build(options, plan).first, "Initial build should succeed");
    events.open((temporary.path / "second.jsonl").string());
    options.resume = true;
    require(run_build(options, plan).first, "Unchanged plan should resume");
    events.close();

    const nlohmann::json skipped = first_event(temporary.path / "second.jsonl", "package_skipped");
    require(skipped.value("node_id", "") == "test:first" && skipped.value("previous", false) &&
                skipped.contains("seconds") && skipped.contains("log"),
            "A skipped node should carry its earlier time and log");

    alfs::runner::BuildMonitor monitor(temporary.path / "second.jsonl");
    static_cast<void>(monitor.update());
    const alfs::runner::MonitoredPackage &first = monitor.view().packages.at(0);
    require(first.status == alfs::runner::PackageRunStatus::Skipped && first.seconds &&
                first.previous && !first.log.empty(),
            "The monitor should show the earlier time of a skipped node");
}

/// @brief Reads every event of a type from an event file, in order.
/// @param path Event file.
/// @param type Event type.
/// @return The events.
/// @throws nlohmann::json::parse_error If a line is not JSON.
std::vector<nlohmann::json> events_of(const std::filesystem::path &path, const std::string &type)
{
    std::vector<nlohmann::json> found;
    std::ifstream input(path);
    for (std::string text; std::getline(input, text);)
    {
        nlohmann::json event = nlohmann::json::parse(text);
        if (event.value("event", "") == type)
            found.push_back(std::move(event));
    }
    return found;
}

/// @brief A source archive that cannot be extracted fails its node like a failed command.
/// @throws std::runtime_error If the checkpoint or the event says otherwise.
void test_unreadable_archive_fails_node()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:broken", "true"}});
    plan.nodes.at("test:broken")
        .artifacts.push_back(
            {"file:///nonexistent/broken-1.0.tar.gz", "broken-1.0.tar.gz", "", "", false});
    std::filesystem::create_directories(options.sources_dir);
    {
        // gzip magic followed by garbage: accepted as a download, unreadable as an archive.
        std::ofstream archive(options.sources_dir / "broken-1.0.tar.gz", std::ios::binary);
        archive << std::string("\x1f\x8b\x08\x00", 4) << std::string(4096, 'z');
    }
    alfs::runner::EventStream &events = alfs::runner::EventStream::process();
    events.open((temporary.path / "events.jsonl").string());
    const bool succeeded = run_build(options, plan).first;
    events.close();
    require(!succeeded, "A node whose archive cannot be extracted fails the build");
    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    require(checkpoint["packages"]["test:broken"].value("status", "") == "failed",
            "The checkpoint marks the node failed, not building");
    const std::vector<nlohmann::json> failed =
        events_of(temporary.path / "events.jsonl", "package_failed");
    require(failed.size() == 1 && failed.front().value("node_id", "") == "test:broken" &&
                failed.front().value("phase", "") == "sources" &&
                !failed.front().value("error", "").empty(),
            "A package_failed event with the sources phase and the reason is written");
}

/// @brief The --break-at node is not counted as done.
/// @throws std::runtime_error If the progress count includes it.
void test_breakpoint_node_is_not_counted()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    const auto plan = make_plan({{"test:first", "true"}, {"test:second", "true"}});
    options.break_at = "test:second";
    alfs::runner::EventStream &events = alfs::runner::EventStream::process();
    events.open((temporary.path / "events.jsonl").string());
    require(run_build(options, plan).first, "Stopping at the breakpoint succeeds");
    events.close();
    const std::vector<nlohmann::json> progress =
        events_of(temporary.path / "events.jsonl", "progress");
    require(!progress.empty() && progress.back().value("done", -1) == 1,
            "Only the node before the breakpoint counts as done");
}

/// @brief A damaged resume unit in the checkpoint makes the unit run again, not throw.
/// @throws std::runtime_error If the resume throws or skips the unit.
void test_damaged_checkpoint_unit_reruns()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:units", "true"}});
    auto &node = plan.nodes.at("test:units");
    node.steps = {{alfs::core::CommandRole::Build,
                   {"printf one >> \"$LFS/units-log\""},
                   false,
                   "package:one"},
                  {alfs::core::CommandRole::Build,
                   {"printf two >> \"$LFS/units-log\""},
                   false,
                   "package:two"}};
    require(run_build(options, plan).first, "The initial build succeeds");
    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    checkpoint["packages"]["test:units"]["units"]["package:one"] = "completed";
    checkpoint["packages"]["test:units"]["units"]["package:two"] = {{"status", 7}};
    std::ofstream(options.log_dir / "build-state.json") << checkpoint.dump();
    node.steps.push_back(
        {alfs::core::CommandRole::Build, {"true"}, false, "package:three"}); // forces a rebuild
    options.resume = true;
    bool threw = false;
    try
    {
        require(run_build(options, plan).first, "The resumed build succeeds");
    }
    catch (const nlohmann::json::exception &)
    {
        threw = true;
    }
    require(!threw, "A damaged checkpoint unit does not throw");
}

/// @brief Mistyped package fields in the checkpoint rebuild the package instead of throwing.
/// @throws std::runtime_error If the resume throws or keeps the package.
void test_mistyped_checkpoint_fields_rebuild()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:typed", "printf built >> \"$LFS/typed-log\""}});
    require(run_build(options, plan).first, "The initial build succeeds");
    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    nlohmann::json &state = checkpoint["packages"]["test:typed"];
    state["status"] = 123;
    state["run_tests"] = "yes";
    state["peak_rss_kb"] = "a lot";
    state["build_tree_path"] = 5;
    checkpoint["temp_system_saved"] = "no";
    std::ofstream(options.log_dir / "build-state.json") << checkpoint.dump();
    options.resume = true;
    bool threw = false;
    try
    {
        require(run_build(options, plan).first, "The resumed build succeeds");
    }
    catch (const nlohmann::json::exception &)
    {
        threw = true;
    }
    require(!threw, "Mistyped checkpoint fields do not throw");
    std::ifstream log(options.rootfs_dir / "typed-log");
    const std::string text((std::istreambuf_iterator<char>(log)), {});
    require(text == "builtbuilt", "A package with a mistyped status is built again");
}

/// @brief Completes an interrupted removal before a stale completed checkpoint can be skipped.
void test_resume_recovers_pending_removal_before_loading_checkpoint()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    const auto plan = make_plan({{"test:removed", "printf built >> $LFS/removal-resume-log"}});
    require(run_build(options, plan).first, "The initial package build should succeed");

    const std::string node_id = "test:removed";
    const alfs::runner::PackageManifest manifest = alfs::runner::compute_manifest_for_paths(
        node_id, plan.nodes.at(node_id).compute_node_hash(), options.rootfs_dir,
        {{"/removal-resume-log", false}}, {}, {});
    require(manifest.files.size() == 1,
            "The resume-removal fixture should record its installed output");
    alfs::runner::save_package_manifest(
        manifest, alfs::runner::package_manifest_path(options.rootfs_dir, node_id),
        options.rootfs_dir);

    alfs::runner::RemovalOptions removal_options;
    removal_options.rootfs_dir = options.rootfs_dir;
    removal_options.log_dir = options.log_dir;
    const auto database = alfs::runner::load_installed_database(options.rootfs_dir);
    const auto removal =
        alfs::runner::plan_package_removal(database, {"test:removed"}, removal_options);
    removal_options.after_update_for_testing = [](alfs::runner::RemovalUpdate update)
    {
        if (update == alfs::runner::RemovalUpdate::InstalledDatabaseUpdated)
            throw std::runtime_error("injected interruption after installed database update");
    };
    bool interrupted = false;
    try
    {
        (void)alfs::runner::execute_package_removal(removal, removal_options);
    }
    catch (const std::runtime_error &)
    {
        interrupted = true;
    }
    require(interrupted, "The removal failpoint should simulate an interrupted transaction");
    require(std::filesystem::exists(options.rootfs_dir / "var/lib/alfs/pending-removal.json"),
            "An interrupted removal should leave its durable journal");
    require(!std::filesystem::exists(options.rootfs_dir / "removal-resume-log"),
            "The package file should already be gone at this failpoint");
    {
        std::ifstream input(options.log_dir / "build-state.json");
        nlohmann::json checkpoint;
        input >> checkpoint;
        require(checkpoint["packages"].contains("test:removed"),
                "The completed checkpoint should survive until recovery runs");
    }
    require(!alfs::runner::load_installed_database(options.rootfs_dir)
                 .packages.contains("test:removed"),
            "The injected failure should occur after the installed record was removed");

    options.resume = true;
    const auto resumed = run_build(options, plan);
    require(resumed.first, "Resume should recover the removal and rebuild the package");
    require_status(resumed.second, "BUILD", "test:removed");
    require(resumed.second.find("[SKIP]  test:removed") == std::string::npos,
            "A stale completed checkpoint must not skip a removed package");
    require(!std::filesystem::exists(options.rootfs_dir / "var/lib/alfs/pending-removal.json"),
            "Recovery should remove the completed journal");
    require(std::filesystem::exists(options.rootfs_dir / "removal-resume-log"),
            "The resumed package should restore its removed file");
    require(
        alfs::runner::load_installed_database(options.rootfs_dir).packages.contains("test:removed"),
        "The installed record should return only after the package was rebuilt");
}

/// @brief Reinstalls completed resume units when removal used another log directory.
void test_resume_reinstalls_completed_units_when_installed_record_is_missing()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    const std::string node_id = "test:multi-unit-removed";
    auto plan = make_plan({{node_id, "true"}});
    plan.nodes.at(node_id).steps = {{alfs::core::CommandRole::Build,
                                     {"printf one >> \"$LFS/multi-unit-resume-log\""},
                                     false,
                                     "package:one"},
                                    {alfs::core::CommandRole::Build,
                                     {"printf two >> \"$LFS/multi-unit-resume-log\""},
                                     false,
                                     "package:two"}};
    require(run_build(options, plan).first, "The initial multi-unit package build should succeed");

    const std::filesystem::path installed_file = options.rootfs_dir / "multi-unit-resume-log";
    const auto read_installed_file = [&installed_file]
    {
        std::ifstream input(installed_file);
        return std::string((std::istreambuf_iterator<char>(input)), {});
    };
    require(read_installed_file() == "onetwo", "Both initial package units should run");

    const alfs::runner::PackageManifest manifest = alfs::runner::compute_manifest_for_paths(
        node_id, plan.nodes.at(node_id).compute_node_hash(), options.rootfs_dir,
        {{"/multi-unit-resume-log", false}}, {}, {});
    require(manifest.files.size() == 1,
            "The multi-unit fixture should record its installed output");
    alfs::runner::save_package_manifest(
        manifest, alfs::runner::package_manifest_path(options.rootfs_dir, node_id),
        options.rootfs_dir);

    const std::filesystem::path removal_logs = temporary.path / "removal-logs";
    alfs::runner::RemovalOptions removal_options;
    removal_options.rootfs_dir = options.rootfs_dir;
    removal_options.log_dir = removal_logs;
    const auto database = alfs::runner::load_installed_database(options.rootfs_dir);
    const auto removal = alfs::runner::plan_package_removal(database, {node_id}, removal_options);
    (void)alfs::runner::execute_package_removal(removal, removal_options);
    require(!std::filesystem::exists(installed_file),
            "Removing the package should delete the files recorded in its manifest");
    require(!alfs::runner::load_installed_database(options.rootfs_dir).packages.contains(node_id),
            "Removing the package should erase its installed record");

    nlohmann::json stale_checkpoint;
    {
        std::ifstream input(options.log_dir / "build-state.json");
        input >> stale_checkpoint;
    }
    const nlohmann::json &stale_package = stale_checkpoint["packages"][node_id];
    require(stale_package["status"] == "completed" &&
                stale_package["units"]["package:one"]["status"] == "completed" &&
                stale_package["units"]["package:two"]["status"] == "completed",
            "The original log directory should retain its stale completed unit checkpoint");

    options.resume = true;
    const auto resumed = run_build(options, plan);
    require(resumed.first, "Resume should reinstall a package missing its installed record");
    require_status(resumed.second, "REBUILD", node_id);
    require(resumed.second.find("[SKIP]  " + node_id + "/package:one") == std::string::npos &&
                resumed.second.find("[SKIP]  " + node_id + "/package:two") == std::string::npos,
            "A stale completed checkpoint must not skip any unit of the removed package");
    require(resumed.second.find("[OK]    " + node_id + "/package:one completed") !=
                    std::string::npos &&
                resumed.second.find("[OK]    " + node_id + "/package:two completed") !=
                    std::string::npos,
            "Resume should execute every unit of the removed package");
    require(read_installed_file() == "onetwo",
            "Re-running all package units should restore the removed files");
    require(alfs::runner::load_installed_database(options.rootfs_dir).packages.contains(node_id),
            "The installed record should return after the package was rebuilt");
}

/// @brief Changed system inputs stop resume without overwriting local edits; acknowledgment is
/// explicit.
/// @param change_fstab Whether to change file contents rather than network settings.
void test_changed_system_configuration(bool change_fstab)
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({{"test:configured", "true"}});
    const auto fstab = temporary.path / "fstab";
    std::ofstream(fstab) << "# original fstab\n";
    plan.system.fstab_file = fstab.string();
    require(run_build(options, plan).first, "Initial build succeeds");

    // Model the checkpoint after the Chapter 9-10 phase completed.
    const auto checkpoint_path = options.log_dir / "build-state.json";
    nlohmann::json checkpoint;
    std::ifstream(checkpoint_path) >> checkpoint;
    checkpoint["system_config_completed"] = true;
    checkpoint["system_config_inputs"] = alfs::runner::system_configuration_inputs(plan);
    std::ofstream(checkpoint_path) << checkpoint.dump(2);
    const auto target = options.rootfs_dir / "etc" / "fstab";
    std::filesystem::create_directories(target.parent_path());
    std::ofstream(target) << "# local edits\n";
    options.resume = true;
    require(run_build(options, plan).first, "Unchanged inputs resume normally");
    const auto unchanged = alfs::runner::inspect_build_status(plan, options);
    require(unchanged.system_config_completed && unchanged.system_config_reconciliation.empty() &&
                unchanged.skip_count == 1,
            "Status considers unchanged completed configuration valid");

    std::ifstream(checkpoint_path) >> checkpoint;

    if (change_fstab)
        std::ofstream(fstab) << "# modified fstab\n";
    else
    {
        plan.system.network_mode = "static";
        plan.system.network_device = "eth0";
        plan.system.ip_address = "192.0.2.2/24";
        plan.system.gateway = "192.0.2.1";
        plan.system.dns_server = "192.0.2.53";
    }
    const auto plan_directory = temporary.path / "plan";
    alfs::core::save_build_plan(plan, plan_directory);
    plan = alfs::core::load_build_plan(plan_directory);
    const auto require_blocked_status = [&]()
    {
        const auto status = alfs::runner::inspect_build_status(plan, options);
        require(!status.system_config_completed && !status.system_config_reconciliation.empty(),
                "Status exposes system configuration reconciliation instead of completion");
        require(status.nodes.empty() && status.skip_count == 0 && status.next_node_id.empty(),
                "Blocked status does not predict skippable packages");
        const auto text = alfs::runner::format_build_status(status, true);
        require(text.find("[BLOCKED] System configuration: reconciliation required") !=
                        std::string::npos &&
                    text.find("[DONE] System configuration") == std::string::npos,
                "Text status explains the reconciliation requirement");
        const auto json = alfs::runner::build_status_to_json(status);
        const auto restored = alfs::runner::build_status_from_json(json);
        require(!restored.system_config_completed &&
                    restored.system_config_reconciliation == status.system_config_reconciliation,
                "JSON status preserves the reconciliation requirement");
    };
    require_blocked_status();
    for (const bool dry_run : {false, true})
    {
        options.dry_run = dry_run;
        bool refused = false;
        try
        {
            (void)run_build(options, plan);
        }
        catch (const std::runtime_error &error)
        {
            refused = std::string(error.what()).find("System configuration inputs changed") !=
                      std::string::npos;
        }
        require(refused, "Changed system inputs require explicit reconciliation, even in dry runs");
    }
    options.dry_run = false;
    std::ifstream target_input(target);
    std::string text;
    std::getline(target_input, text);
    require(text == "# local edits", "Local target edits are preserved");
    nlohmann::json after;
    std::ifstream(checkpoint_path) >> after;
    require(after == checkpoint, "Refusal does not mutate the checkpoint");

    // A legacy boolean-only checkpoint must not silently adopt unknown inputs.
    after.erase("system_config_inputs");
    std::ofstream(checkpoint_path) << after.dump(2);
    require_blocked_status();
    bool legacy_refused = false;
    try
    {
        (void)run_build(options, plan);
    }
    catch (const std::runtime_error &error)
    {
        legacy_refused = std::string(error.what()).find("legacy checkpoint") != std::string::npos;
    }
    require(legacy_refused, "Legacy completed configuration requires reconciliation");

    // After manual reconciliation the operator acknowledges exactly the current inputs: with
    // --accept-system-config, whose dry run records nothing, or by editing the checkpoint.
    if (change_fstab)
    {
        after["system_config_inputs"] = alfs::runner::system_configuration_inputs(plan);
        std::ofstream(checkpoint_path) << after.dump(2);
    }
    else
    {
        options.accept_system_config = true;
        options.dry_run = true;
        const auto preview = run_build(options, plan);
        require(preview.first && preview.second.find("[DRY-RUN CONFIG] Would record the changed "
                                                     "system configuration") != std::string::npos,
                "A dry run with --accept-system-config previews the acknowledgment");
        nlohmann::json previewed;
        std::ifstream(checkpoint_path) >> previewed;
        require(previewed == after, "A dry run with --accept-system-config records nothing");
        require_blocked_status();
        options.dry_run = false;
        const auto accepted = run_build(options, plan);
        require(accepted.first &&
                    accepted.second.find("[CONFIG] Recording the changed system configuration") !=
                        std::string::npos,
                "--accept-system-config records the reconciled inputs");
        options.accept_system_config = false;
        std::ifstream accepted_target(target);
        std::getline(accepted_target, text);
        require(text == "# local edits", "--accept-system-config rewrites no target file");
    }
    require(run_build(options, plan).first, "Explicitly acknowledged inputs allow resume");
    const auto acknowledged = alfs::runner::inspect_build_status(plan, options);
    require(acknowledged.system_config_completed &&
                acknowledged.system_config_reconciliation.empty() && acknowledged.skip_count == 1,
            "Acknowledgment restores valid status and package predictions");
}

} // namespace

/// @brief Runs package-level resume and dependency-cascade tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("changed_system_configuration_fstab",
              [&] { test_changed_system_configuration(true); });
    cases.run("changed_system_configuration_network",
              [&] { test_changed_system_configuration(false); });
    cases.run("regenerated_plan_skips_unchanged_nodes",
              test_regenerated_plan_skips_unchanged_nodes);
    cases.run("plan_write_failure_reported", test_plan_write_failure_reported);
    cases.run("changed_and_inserted_nodes_rebuild_correctly",
              test_changed_and_inserted_nodes_rebuild_correctly);
    cases.run("cascade_can_be_disabled", test_cascade_can_be_disabled);
    cases.run("resume_skips_missing_source_artifacts", test_resume_skips_missing_source_artifacts);
    cases.run("enabling_tests_rebuilds_completed_node",
              test_enabling_tests_rebuilds_completed_node);
    cases.run("grouped_recipe_retries_failed_suffix", test_grouped_recipe_retries_failed_suffix);
    cases.run("breakpoint_resumes_from_checkpoint", test_breakpoint_resumes_from_checkpoint);
    cases.run("skipped_nodes_keep_earlier_metrics", test_skipped_nodes_keep_earlier_metrics);
    cases.run("unreadable_archive_fails_node", test_unreadable_archive_fails_node);
    cases.run("breakpoint_node_is_not_counted", test_breakpoint_node_is_not_counted);
    cases.run("damaged_checkpoint_unit_reruns", test_damaged_checkpoint_unit_reruns);
    cases.run("mistyped_checkpoint_fields_rebuild", test_mistyped_checkpoint_fields_rebuild);
    cases.run("resume_recovers_pending_removal_before_loading_checkpoint",
              test_resume_recovers_pending_removal_before_loading_checkpoint);
    cases.run("resume_reinstalls_completed_units_when_installed_record_is_missing",
              test_resume_reinstalls_completed_units_when_installed_record_is_missing);
    return cases.finish();
}
