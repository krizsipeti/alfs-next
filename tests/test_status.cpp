#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildStatus.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Owns an isolated temporary directory for status tests.
struct TemporaryDirectory
{
    std::filesystem::path path;

    /// @brief Creates a unique temporary directory for the tests.
    ///
    /// @throws std::filesystem::filesystem_error If the temporary directory cannot be created.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-status");
        std::filesystem::create_directories(path);
    }

    /// @brief Removes the temporary test directory without throwing.
    ///
    /// @throws None.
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

/// @brief Creates a minimal build plan with a dependency chain.
///
/// @param entries Ordered pairs of node IDs and their dependency IDs.
/// @return Build plan containing one build step for each node.
/// @throws None.
alfs::core::BuildPlan
make_plan(const std::vector<std::pair<std::string, std::vector<std::string>>> &entries)
{
    alfs::core::BuildPlan plan;
    plan.distro_name = "status-test";
    plan.profile = "lfs";
    plan.target_arch = "x86_64";
    plan.init_system = "systemd";
    for (const auto &[node_id, dependencies] : entries)
    {
        alfs::core::PackageNode node;
        node.node_id = node_id;
        node.name = node_id;
        node.context = alfs::core::ExecContext::HostCrossUser;
        node.resolved_dependencies = dependencies;
        node.steps.push_back({alfs::core::CommandRole::Build, {"printf " + node_id}, false});
        plan.execution_order.push_back(node_id);
        plan.nodes.emplace(node_id, std::move(node));
    }
    return plan;
}

/// @brief Produces isolated paths for a status inspection.
///
/// @param directory Temporary directory reserved for the test.
/// @return Build options using paths beneath the temporary directory.
/// @throws None.
alfs::runner::BuildOptions make_options(const std::filesystem::path &directory)
{
    alfs::runner::BuildOptions options;
    options.rootfs_dir = directory / "rootfs";
    options.log_dir = directory / "logs";
    return options;
}

/// @brief Creates one completed or incomplete package checkpoint entry.
///
/// @param node Package node represented by the entry.
/// @param status Saved package completion state.
/// @param run_tests Whether package tests were enabled for that build.
/// @return JSON package checkpoint state.
/// @throws std::runtime_error If computing the node hash fails.
nlohmann::json package_state(const alfs::core::PackageNode &node,
                             const std::string &status = "completed", bool run_tests = false)
{
    return {{"status", status},
            {"node_hash", node.compute_node_hash()},
            {"run_tests", run_tests},
            {"units", nlohmann::json::object()}};
}

/// @brief Writes a schema-v7 checkpoint for the supplied package states.
///
/// @param options Paths used by the status analyzer.
/// @param plan Plan whose environment identifies the checkpoint.
/// @param packages Package states keyed by node ID.
/// @throws std::runtime_error If the checkpoint file cannot be created.
void write_checkpoint(const alfs::runner::BuildOptions &options, const alfs::core::BuildPlan &plan,
                      const nlohmann::json &packages)
{
    const auto normalized = alfs::runner::normalize_build_options(options);
    std::filesystem::create_directories(normalized.log_dir);
    const nlohmann::json checkpoint = {{"version", 7},
                                       {"rootfs", normalized.rootfs_dir.string()},
                                       {"sources", normalized.sources_dir.string()},
                                       {"profile", plan.profile},
                                       {"target_arch", plan.target_arch},
                                       {"init_system", plan.init_system},
                                       {"host_requirements_passed", true},
                                       {"bootstrap_completed", false},
                                       {"chroot_setup_completed", true},
                                       {"system_config_completed", false},
                                       {"packages", packages}};
    std::ofstream output(normalized.log_dir / "build-state.json");
    if (!output)
    {
        throw std::runtime_error("Unable to create test build checkpoint.");
    }
    output << checkpoint.dump(2);
}

/// @brief Finds the report entry for the requested node.
///
/// @param report Status report containing ordered node entries.
/// @param node_id Node identifier to locate.
/// @return Matching status entry.
/// @throws std::runtime_error If the node is not present in the report.
const alfs::runner::BuildNodeStatus &find_node(const alfs::runner::BuildStatusReport &report,
                                               std::string_view node_id)
{
    for (const auto &node : report.nodes)
    {
        if (node.node_id == node_id)
        {
            return node;
        }
    }
    throw std::runtime_error("Missing status entry for " + std::string(node_id));
}

/// @brief Checks fresh plans, setup phases, and default terminal formatting.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_fresh_plan_reports_builds_and_pending_phases()
{
    const TemporaryDirectory temporary;
    auto plan = make_plan({{"first", {}}, {"second", {"first"}}});
    const std::string first_hash = plan.nodes.at("first").compute_node_hash();
    plan.nodes.at("first").estimated_sbu = 0.4;
    plan.nodes.at("second").estimated_sbu = 0.6;
    plan.nodes.at("first").estimated_disk_mb = 512.0;
    plan.nodes.at("second").estimated_disk_mb = 1024.0;
    require(plan.nodes.at("first").compute_node_hash() == first_hash,
            "Disk estimates must not change content-addressed node hashes.");
    const auto report = alfs::runner::inspect_build_status(plan, make_options(temporary.path));

    require(!report.checkpoint_exists, "Fresh plan must report no checkpoint.");
    require(report.total == 2 && report.build_count == 2 && report.skip_count == 0 &&
                report.rebuild_count == 0,
            "Fresh plan must classify every node as BUILD.");
    require(find_node(report, "first").action == alfs::runner::BuildNodeAction::Build &&
                find_node(report, "second").action == alfs::runner::BuildNodeAction::Build,
            "Fresh plan nodes must be marked BUILD.");
    require(!report.host_requirements_passed && !report.bootstrap_completed &&
                !report.chroot_setup_completed && !report.system_config_completed,
            "Fresh plan setup phases must all be pending.");
    require(std::abs(report.total_estimated_sbu - 1.0) < 1e-9 &&
                std::abs(report.remaining_estimated_sbu - 1.0) < 1e-9,
            "Fresh status report must include all plan SBU as remaining.");
    require(std::abs(plan.total_estimated_disk_mb() - 1536.0) < 1e-9 &&
                std::abs(report.total_estimated_disk_mb - 1536.0) < 1e-9 &&
                std::abs(report.remaining_estimated_disk_mb - 1536.0) < 1e-9,
            "Fresh status report must include all plan disk space as remaining.");
    const std::string formatted = alfs::runner::format_build_status(report);
    require(formatted.find("[PENDING] Host requirements") != std::string::npos &&
                formatted.find("Next node: first") != std::string::npos &&
                formatted.find("[BUILD] first") != std::string::npos &&
                formatted.find("Estimated SBU: 1.0 total | 1.0 remaining") != std::string::npos &&
                formatted.find("Estimated disk: 1.50 GB total | 1.50 GB remaining") !=
                    std::string::npos,
            "Status output must show setup, next node, action, and both estimates.");
}

/// @brief Checks failed nodes and downstream dependency cascade predictions.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_partial_checkpoint_cascade_predictions()
{
    const TemporaryDirectory temporary;
    auto plan = make_plan(
        {{"base", {}}, {"failed", {"base"}}, {"consumer", {"failed"}}, {"leaf", {"consumer"}}});
    plan.nodes.at("base").estimated_sbu = 0.5;
    plan.nodes.at("failed").estimated_sbu = 1.2;
    plan.nodes.at("consumer").estimated_sbu = 2.3;
    plan.nodes.at("leaf").estimated_sbu = 3.0;
    plan.nodes.at("base").estimated_disk_mb = 512.0;
    plan.nodes.at("failed").estimated_disk_mb = 256.0;
    plan.nodes.at("consumer").estimated_disk_mb = 1024.0;
    plan.nodes.at("leaf").estimated_disk_mb = 2048.0;
    auto options = make_options(temporary.path);
    nlohmann::json packages = nlohmann::json::object();
    packages["base"] = package_state(plan.nodes.at("base"));
    packages["failed"] = package_state(plan.nodes.at("failed"), "failed");
    packages["consumer"] = package_state(plan.nodes.at("consumer"));
    packages["leaf"] = package_state(plan.nodes.at("leaf"));
    write_checkpoint(options, plan, packages);

    const auto cascaded = alfs::runner::inspect_build_status(plan, options);
    require(cascaded.checkpoint_exists && cascaded.skip_count == 1 && cascaded.rebuild_count == 3,
            "Completed base should skip while failed node and dependents rebuild.");
    require(find_node(cascaded, "base").action == alfs::runner::BuildNodeAction::Skip &&
                find_node(cascaded, "failed").action == alfs::runner::BuildNodeAction::Rebuild &&
                find_node(cascaded, "consumer").action == alfs::runner::BuildNodeAction::Rebuild &&
                find_node(cascaded, "leaf").action == alfs::runner::BuildNodeAction::Rebuild,
            "Default cascade classification must match executor resume behavior.");
    require(find_node(cascaded, "failed").reasons ==
                    std::vector<std::string>{"previous build incomplete/failed"} &&
                find_node(cascaded, "consumer").reasons ==
                    std::vector<std::string>{"dependency failed changed"},
            "Rebuild explanations must identify failure and dependency cascade.");
    require(cascaded.host_requirements_passed && !cascaded.bootstrap_completed &&
                cascaded.chroot_setup_completed && !cascaded.system_config_completed,
            "Checkpoint setup phases must be reported individually.");
    require(std::abs(cascaded.total_estimated_sbu - 7.0) < 1e-9 &&
                std::abs(cascaded.remaining_estimated_sbu - 6.5) < 1e-9,
            "Remaining estimate must include rebuilt nodes but not skipped nodes.");
    require(std::abs(cascaded.total_estimated_disk_mb - 3840.0) < 1e-9 &&
                std::abs(cascaded.remaining_estimated_disk_mb - 3328.0) < 1e-9,
            "Disk estimate must include rebuilt nodes but not skipped nodes.");
    require(alfs::runner::format_build_status(cascaded).find(
                "Estimated SBU: 7.0 total | 6.5 remaining") != std::string::npos,
            "Formatted status must report total and remaining SBU.");
    require(alfs::runner::format_build_status(cascaded).find(
                "Estimated disk: 3.75 GB total | 3.25 GB remaining") != std::string::npos,
            "Formatted status must report total and remaining disk space.");

    options.cascade_rebuild = false;
    const auto uncascaded = alfs::runner::inspect_build_status(plan, options);
    require(uncascaded.skip_count == 3 && uncascaded.rebuild_count == 1 &&
                std::abs(uncascaded.total_estimated_sbu - 7.0) < 1e-9 &&
                std::abs(uncascaded.remaining_estimated_sbu - 1.2) < 1e-9 &&
                std::abs(uncascaded.remaining_estimated_disk_mb - 256.0) < 1e-9 &&
                find_node(uncascaded, "consumer").action == alfs::runner::BuildNodeAction::Skip &&
                find_node(uncascaded, "leaf").action == alfs::runner::BuildNodeAction::Skip,
            "Disabling cascade must preserve completed downstream nodes.");
}

/// @brief Checks enabling package tests marks a completed node for rebuilding.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_enabling_tests_is_a_rebuild_reason()
{
    const TemporaryDirectory temporary;
    const auto plan = make_plan({{"tested", {}}});
    auto options = make_options(temporary.path);
    nlohmann::json packages = nlohmann::json::object();
    packages["tested"] = package_state(plan.nodes.at("tested"), "completed", false);
    write_checkpoint(options, plan, packages);
    options.run_tests = true;

    const auto report = alfs::runner::inspect_build_status(plan, options);
    require(find_node(report, "tested").action == alfs::runner::BuildNodeAction::Rebuild &&
                find_node(report, "tested").reasons == std::vector<std::string>{"tests enabled"},
            "Turning tests on must rebuild and explain the changed test setting.");
}

/// @brief Rebuilds critical toolchain packages without disturbing other nodes.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_critical_test_level_selects_toolchain_packages()
{
    const TemporaryDirectory temporary;
    auto plan = make_plan({{"lfs:ch-system-gcc", {}}, {"lfs:ch-system-bash", {}}});
    auto &gcc = plan.nodes.at("lfs:ch-system-gcc");
    gcc.book = alfs::core::BookSource::LFS;
    gcc.xml_id = "ch-system-gcc";
    auto &bash = plan.nodes.at("lfs:ch-system-bash");
    bash.book = alfs::core::BookSource::LFS;
    bash.xml_id = "ch-system-bash";

    auto options = make_options(temporary.path);
    options.test_level = "critical";
    nlohmann::json packages = nlohmann::json::object();
    packages["lfs:ch-system-gcc"] = package_state(gcc);
    packages["lfs:ch-system-bash"] = package_state(bash);
    write_checkpoint(options, plan, packages);

    const auto report = alfs::runner::inspect_build_status(plan, options);
    require(find_node(report, "lfs:ch-system-gcc").action ==
                    alfs::runner::BuildNodeAction::Rebuild &&
                find_node(report, "lfs:ch-system-gcc").reasons ==
                    std::vector<std::string>{"tests enabled"},
            "Critical test level must rebuild the GCC toolchain node to run tests.");
    require(find_node(report, "lfs:ch-system-bash").action == alfs::runner::BuildNodeAction::Skip,
            "Critical test level must leave non-critical completed nodes skipped.");
}

/// @brief Checks completed grouped units and the remaining unit count.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_grouped_recipe_unit_progress()
{
    const TemporaryDirectory temporary;
    auto plan = make_plan({{"group", {}}});
    auto &node = plan.nodes.at("group");
    node.steps.clear();
    node.steps.push_back({alfs::core::CommandRole::Build, {"printf one"}, false, "package:one"});
    node.steps.push_back({alfs::core::CommandRole::Build, {"printf two"}, false, "package:two"});
    node.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf three"}, false, "package:three"});

    nlohmann::json state = package_state(node, "failed");
    state["units"]["package:one"] = {{"status", "completed"},
                                     {"node_hash", node.compute_step_hash(node.steps[0])}};
    state["units"]["package:two"] = {{"status", "completed"},
                                     {"node_hash", node.compute_step_hash(node.steps[1])}};
    const nlohmann::json packages = {{"group", state}};
    const auto options = make_options(temporary.path);
    write_checkpoint(options, plan, packages);

    const auto report = alfs::runner::inspect_build_status(plan, options);
    const auto &group = find_node(report, "group");
    require(group.has_resume_units && group.completed_units == 2 && group.total_units == 3,
            "Grouped recipe must report two completed units out of three.");
    require(alfs::runner::format_build_status(report).find("[2/3 units]") != std::string::npos,
            "Default status output must include grouped unit progress.");
}

/// @brief Checks rootfs and profile mismatches are rejected by shared validation.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_checkpoint_environment_mismatch()
{
    const TemporaryDirectory temporary;
    const auto plan = make_plan({{"node", {}}});
    const auto options = make_options(temporary.path);
    const nlohmann::json packages = {{"node", package_state(plan.nodes.at("node"))}};
    write_checkpoint(options, plan, packages);

    auto wrong_rootfs = options;
    wrong_rootfs.rootfs_dir = temporary.path / "other-rootfs";
    bool rootfs_rejected = false;
    try
    {
        (void)alfs::runner::inspect_build_status(plan, wrong_rootfs);
    }
    catch (const std::runtime_error &)
    {
        rootfs_rejected = true;
    }
    require(rootfs_rejected, "Rootfs mismatch must reject the checkpoint.");

    auto wrong_profile = plan;
    wrong_profile.profile = "mlfs";
    bool profile_rejected = false;
    try
    {
        (void)alfs::runner::inspect_build_status(wrong_profile, options);
    }
    catch (const std::runtime_error &)
    {
        profile_rejected = true;
    }
    require(profile_rejected, "Profile mismatch must reject the checkpoint.");
}

/// @brief Checks that build paths resolve the links leading to the rootfs, never one inside it.
///
/// @details libarchive refuses to extract through a symbolic link anywhere in
/// the destination path (`/home -> var/home` on Fedora Atomic, a linked
/// `/mnt/lfs`), so the rootfs path is resolved; a link a build step planted
/// inside the rootfs must not be followed.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_linked_rootfs_paths()
{
    namespace fs = std::filesystem;
    const TemporaryDirectory temporary;
    const fs::path real = fs::canonical(temporary.path) / "real";
    const fs::path linked = temporary.path / "linked";
    fs::create_directories(real / "rootfs");
    fs::create_directories(temporary.path / "elsewhere");
    fs::create_directory_symlink(real, linked);
    fs::create_directory_symlink(temporary.path / "elsewhere", real / "rootfs" / "sources");

    auto options = make_options(linked);
    auto normalized = alfs::runner::normalize_build_options(options);
    require(normalized.rootfs_dir == real / "rootfs",
            "a rootfs reached through a link is resolved: " + normalized.rootfs_dir.string());
    require(normalized.sources_dir == real / "rootfs" / "sources",
            "a link inside the rootfs is not followed: " + normalized.sources_dir.string());
    for (const fs::path &sources : {linked / "rootfs" / "sources", real / "rootfs" / "sources"})
    {
        options.sources_dir = sources;
        require(alfs::runner::normalize_build_options(options).sources_dir ==
                    real / "rootfs" / "sources",
                "sources inside the rootfs keep their in-root part however the rootfs is spelled");
    }
    options.build_tree_dir = linked / "trees";
    require(alfs::runner::normalize_build_options(options).build_tree_dir == real / "trees",
            "a build tree directory outside the rootfs is resolved");

    // Earlier versions recorded the paths as typed, links included.
    const auto plan = make_plan({{"node", {}}});
    options = make_options(linked);
    write_checkpoint(options, plan, {{"node", package_state(plan.nodes.at("node"))}});
    const fs::path checkpoint_path = real / "logs" / "build-state.json";
    nlohmann::json checkpoint;
    {
        std::ifstream input(checkpoint_path);
        checkpoint = nlohmann::json::parse(input);
    }
    checkpoint["rootfs"] = (linked / "rootfs").string();
    checkpoint["sources"] = (linked / "rootfs" / "sources").string();
    {
        std::ofstream output(checkpoint_path);
        output << checkpoint.dump(2);
    }
    const auto report = alfs::runner::inspect_build_status(plan, options);
    require(find_node(report, "node").action == alfs::runner::BuildNodeAction::Skip,
            "a checkpoint that names the rootfs through a link still belongs to it");
}

/// @brief Checks optimization changes rebuild only eligible chroot package nodes.
///
/// @return No value.
/// @throws std::runtime_error If a status assertion fails.
void test_optimization_flags_hash_only_eligible_packages()
{
    const TemporaryDirectory temporary;
    auto plan =
        make_plan({{"lfs:host-tool", {}}, {"lfs:ch-system-glibc", {}}, {"blfs:sample", {}}});
    plan.nodes.at("lfs:host-tool").context = alfs::core::ExecContext::HostCrossUser;
    plan.nodes.at("lfs:ch-system-glibc").context = alfs::core::ExecContext::ChrootRoot;
    plan.nodes.at("lfs:ch-system-glibc").xml_id = "ch-system-glibc";
    plan.nodes.at("blfs:sample").context = alfs::core::ExecContext::ChrootRoot;
    plan.nodes.at("blfs:sample").xml_id = "sample";

    auto options = make_options(temporary.path);
    options.cflags = "-O3 -march=native";
    options.opt_blacklist_path = temporary.path / "opt_blacklist.toml";
    {
        std::ofstream blacklist(options.opt_blacklist_path);
        blacklist << "packages = [\"ch-system-glibc\"]\n";
    }

    nlohmann::json packages = nlohmann::json::object();
    for (const std::string &node_id : plan.execution_order)
        packages[node_id] = package_state(plan.nodes.at(node_id));
    write_checkpoint(options, plan, packages);

    const auto report = alfs::runner::inspect_build_status(plan, options);
    require(find_node(report, "lfs:host-tool").action == alfs::runner::BuildNodeAction::Skip &&
                find_node(report, "lfs:ch-system-glibc").action ==
                    alfs::runner::BuildNodeAction::Skip &&
                find_node(report, "blfs:sample").action == alfs::runner::BuildNodeAction::Rebuild,
            "Optimization changes must hash only eligible, non-blacklisted chroot packages.");
}
} // namespace

/// @brief Runs the build-status inspection tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a status assertion fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("fresh_plan_reports_builds_and_pending_phases",
              test_fresh_plan_reports_builds_and_pending_phases);
    cases.run("partial_checkpoint_cascade_predictions",
              test_partial_checkpoint_cascade_predictions);
    cases.run("enabling_tests_is_a_rebuild_reason", test_enabling_tests_is_a_rebuild_reason);
    cases.run("critical_test_level_selects_toolchain_packages",
              test_critical_test_level_selects_toolchain_packages);
    cases.run("grouped_recipe_unit_progress", test_grouped_recipe_unit_progress);
    cases.run("checkpoint_environment_mismatch", test_checkpoint_environment_mismatch);
    cases.run("linked_rootfs_paths", test_linked_rootfs_paths);
    cases.run("optimization_flags_hash_only_eligible_packages",
              test_optimization_flags_hash_only_eligible_packages);
    return cases.finish();
}
