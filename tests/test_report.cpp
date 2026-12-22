#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Owns an isolated temporary directory for report tests.
struct TemporaryDirectory
{
    std::filesystem::path path;

    /// @brief Creates a unique temporary directory for the tests.
    ///
    /// @return No value.
    /// @throws std::filesystem::filesystem_error If creation fails.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-report");
        std::filesystem::create_directories(path);
    }

    /// @brief Removes the temporary directory without throwing during cleanup.
    ///
    /// @return No value.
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

/// @brief Builds a minimal plan containing the supplied package identifiers.
///
/// @param node_ids Node identifiers in execution order.
/// @return Plan with one named node for each identifier.
/// @throws None.
alfs::core::BuildPlan make_plan(const std::vector<std::string> &node_ids)
{
    alfs::core::BuildPlan plan;
    plan.distro_name = "report-test";
    plan.profile = "mlfs";
    plan.target_arch = "x86_64";
    plan.init_system = "systemd";
    for (const std::string &node_id : node_ids)
    {
        alfs::core::PackageNode node;
        node.node_id = node_id;
        node.name = node_id;
        node.estimated_sbu = 1.0;
        node.estimated_disk_mb = 100.0;
        plan.execution_order.push_back(node_id);
        plan.nodes.emplace(node_id, std::move(node));
    }
    return plan;
}

/// @brief Creates options with isolated rootfs and checkpoint locations.
///
/// @param directory Temporary directory reserved for the test.
/// @return Build options whose paths are contained under the directory.
/// @throws None.
alfs::runner::BuildOptions make_options(const std::filesystem::path &directory)
{
    alfs::runner::BuildOptions options;
    options.rootfs_dir = directory / "rootfs";
    options.log_dir = directory / "logs";
    options.output_file = directory / "rootfs.tar.zst";
    return options;
}

/// @brief Writes a checkpoint (schema v7 unless told otherwise) for report analyzer tests.
///
/// @param options Environment paths used to validate the checkpoint.
/// @param plan Plan whose global metadata identifies the environment.
/// @param packages Per-node checkpoint entries.
/// @param version Schema version written into the checkpoint.
/// @return No value.
/// @throws std::runtime_error If the checkpoint cannot be written.
void write_checkpoint(const alfs::runner::BuildOptions &options, const alfs::core::BuildPlan &plan,
                      const nlohmann::json &packages, int version = 7)
{
    const auto normalized = alfs::runner::normalize_build_options(options);
    std::filesystem::create_directories(normalized.log_dir);
    const nlohmann::json checkpoint = {{"version", version},
                                       {"rootfs", normalized.rootfs_dir.string()},
                                       {"sources", normalized.sources_dir.string()},
                                       {"profile", plan.profile},
                                       {"target_arch", plan.target_arch},
                                       {"init_system", plan.init_system},
                                       {"host_requirements_passed", true},
                                       {"bootstrap_completed", true},
                                       {"chroot_setup_completed", true},
                                       {"system_config_completed", true},
                                       {"packages", packages}};
    std::ofstream output(normalized.log_dir / "build-state.json");
    if (!output)
        throw std::runtime_error("Unable to create report test checkpoint.");
    output << checkpoint.dump(2);
    if (!output)
        throw std::runtime_error("Unable to write report test checkpoint.");
}

/// @brief Finds a report entry by node identifier.
///
/// @param report Report whose entries are searched.
/// @param node_id Identifier to locate.
/// @return Matching report entry.
/// @throws std::runtime_error If no matching entry exists.
const alfs::runner::BuildReportEntry &find_entry(const alfs::runner::BuildReport &report,
                                                 const std::string &node_id)
{
    for (const auto &entry : report.nodes)
    {
        if (entry.node_id == node_id)
            return entry;
    }
    throw std::runtime_error("Missing report entry for " + node_id);
}

/// @brief Verifies the executor records elapsed time and safe rootfs disk deltas.
///
/// @return No value.
/// @throws std::runtime_error If execution, checkpoint, or resume assertions fail.
void test_executor_records_metrics_and_preserves_resume_hashes()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    std::filesystem::create_directories(options.rootfs_dir / "etc");
    std::filesystem::create_directories(options.rootfs_dir / "sources");
    std::filesystem::create_directory_symlink("/proc", options.rootfs_dir / "proc");

    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    alfs::core::PackageNode package;
    package.node_id = "test:metrics";
    package.name = "Metrics package";
    package.context = alfs::core::ExecContext::HostCrossUser;
    // Holding a 40 MB string in bash makes the peak memory measurable.
    package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"printf x >> \"$LFS/etc/report-marker\"",
          "x=$(head -c 40000000 /dev/zero | tr '\\0' a); test ${#x} -eq 40000000"},
         false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);
    const std::string original_hash = plan.nodes.at(package.node_id).compute_node_hash();

    alfs::runner::Executor executor(options);
    require(executor.execute_plan(plan), "Package should complete with a symlink-heavy rootfs.");

    nlohmann::json checkpoint;
    {
        const auto normalized = alfs::runner::normalize_build_options(options);
        std::ifstream input(normalized.log_dir / "build-state.json");
        require(static_cast<bool>(input), "Executor should write build-state.json.");
        input >> checkpoint;
    }
    const auto &state = checkpoint["packages"]["test:metrics"];
    require(state["node_hash"] == original_hash,
            "Recorded metrics must not alter the content-addressed node hash.");
    require(state["elapsed_seconds"].is_number_integer(),
            "Completed package should record integer elapsed_seconds.");
    require(state["disk_delta_mb"].is_number() && state["disk_delta_mb"].get<double>() > 0.0,
            "Completed package should record a positive rootfs disk delta.");
    require(checkpoint["version"] == alfs::runner::kBuildCheckpointVersion &&
                state["peak_rss_kb"].is_number_integer() &&
                state["peak_rss_kb"].get<std::int64_t>() >= 30000,
            "A schema-v8 checkpoint should record the package's peak memory: " + state.dump());
    bool log_has_peak = false;
    for (const auto &log : std::filesystem::directory_iterator(
             alfs::runner::normalize_build_options(options).log_dir / "packages"))
    {
        std::ifstream log_file(log.path());
        const std::string text((std::istreambuf_iterator<char>(log_file)),
                               std::istreambuf_iterator<char>());
        log_has_peak = log_has_peak || text.find("alfs-next: peak memory") != std::string::npos;
    }
    require(log_has_peak, "The package log should end with the peak memory.");
    require(std::filesystem::is_symlink(options.rootfs_dir / "proc"),
            "Rootfs measurement must leave symlinked proc entries untouched.");

    const auto report = alfs::runner::generate_build_report(plan, options);
    require(find_entry(report, "test:metrics").actual_disk_delta_mb.has_value(),
            "Report should expose recorded package disk deltas.");

    options.resume = true;
    alfs::runner::Executor resumed_executor(options);
    require(resumed_executor.execute_plan(plan),
            "Unchanged package should remain resumable after metric recording.");
    std::ifstream resumed_input(alfs::runner::normalize_build_options(options).log_dir /
                                "build-state.json");
    nlohmann::json resumed_checkpoint;
    resumed_input >> resumed_checkpoint;
    require(resumed_checkpoint["packages"]["test:metrics"]["node_hash"] == original_hash &&
                resumed_checkpoint["packages"]["test:metrics"]["elapsed_seconds"] ==
                    state["elapsed_seconds"],
            "Resume should preserve the completed node hash and recorded metrics.");
    std::ifstream marker(options.rootfs_dir / "etc" / "report-marker");
    std::string marker_contents;
    marker >> marker_contents;
    require(marker_contents == "x",
            "Unchanged completed package should not execute again on resume.");
}

/// @brief Verifies failed package attempts retain their measured time and disk delta.
///
/// @return No value.
/// @throws std::runtime_error If the failed attempt metrics are missing.
void test_executor_records_failed_package_metrics()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    std::filesystem::create_directories(options.rootfs_dir / "etc");
    std::filesystem::create_directories(options.rootfs_dir / "sources");

    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    alfs::core::PackageNode package;
    package.node_id = "test:failed-metrics";
    package.name = "Failed metrics package";
    package.context = alfs::core::ExecContext::HostCrossUser;
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"printf partial > \"$LFS/etc/partial-install\"; false"},
                             false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);

    alfs::runner::Executor executor(options);
    require(!executor.execute_plan(plan), "Deliberately failing package should report failure.");
    const auto normalized = alfs::runner::normalize_build_options(options);
    std::ifstream input(normalized.log_dir / "build-state.json");
    nlohmann::json checkpoint;
    input >> checkpoint;
    const auto &state = checkpoint["packages"]["test:failed-metrics"];
    require(state["status"] == "failed" && state["elapsed_seconds"].is_number_integer() &&
                state["disk_delta_mb"].is_number() && state["disk_delta_mb"].get<double>() > 0.0,
            "Failed package should checkpoint elapsed time and rootfs disk delta.");
}

/// @brief Verifies SBU calibration, legacy fields, totals, and slowest-node ordering.
///
/// @return No value.
/// @throws std::runtime_error If report values or formatting are incorrect.
void test_report_calibrates_sbu_and_handles_legacy_entries()
{
    const TemporaryDirectory temporary;
    auto options = make_options(temporary.path);
    auto plan = make_plan({"mlfs:ch-tools-binutils-pass1", "mlfs:package-fast", "mlfs:package-slow",
                           "mlfs:legacy-package"});
    plan.nodes.at("mlfs:ch-tools-binutils-pass1").estimated_sbu = 1.0;
    plan.nodes.at("mlfs:package-fast").estimated_sbu = 0.5;
    plan.nodes.at("mlfs:package-slow").estimated_sbu = 2.0;
    plan.nodes.at("mlfs:legacy-package").estimated_sbu = 0.25;
    plan.nodes.at("mlfs:package-fast").estimated_disk_mb = 20.0;
    plan.nodes.at("mlfs:package-slow").estimated_disk_mb = 30.0;

    nlohmann::json packages = nlohmann::json::object();
    packages["mlfs:ch-tools-binutils-pass1"] = {
        {"status", "completed"}, {"elapsed_seconds", 100}, {"disk_delta_mb", 12.5}};
    packages["mlfs:package-fast"] = {
        {"status", "completed"}, {"elapsed_seconds", 50}, {"disk_delta_mb", -2.0}};
    packages["mlfs:package-slow"] = {
        {"status", "failed"}, {"elapsed_seconds", 300}, {"disk_delta_mb", 10.0}};
    packages["mlfs:legacy-package"] = {{"status", "completed"}};
    write_checkpoint(options, plan, packages);

    const auto report = alfs::runner::generate_build_report(plan, options);
    require(report.measured_sbu_seconds == 100.0,
            "MLFS Binutils pass 1 duration should calibrate one SBU.");
    require(find_entry(report, "mlfs:package-fast").actual_sbu.has_value() &&
                std::abs(*find_entry(report, "mlfs:package-fast").actual_sbu - 0.5) < 1e-9,
            "Downstream actual SBU should use the measured baseline.");
    require(!find_entry(report, "mlfs:legacy-package").actual_sbu &&
                !find_entry(report, "mlfs:legacy-package").elapsed_seconds &&
                !find_entry(report, "mlfs:legacy-package").actual_disk_delta_mb,
            "Legacy checkpoint entries without metrics should remain supported.");
    require(report.completed_count == 3 && report.total_count == 4,
            "Report should count completed nodes and all planned nodes.");
    require(report.slowest_nodes.size() == 3 &&
                report.slowest_nodes[0].node_id == "mlfs:package-slow" &&
                report.slowest_nodes[1].node_id == "mlfs:ch-tools-binutils-pass1",
            "Slowest nodes should be ranked by descending wall-clock duration.");
    require(report.total_actual_sbu.has_value() && std::abs(*report.total_actual_sbu - 4.5) < 1e-9,
            "Total actual SBU should sum entries with recorded durations.");
    require(report.total_actual_disk_mb.has_value() &&
                std::abs(*report.total_actual_disk_mb - 20.5) < 1e-9,
            "Total actual disk delta should retain signed package changes.");
    const std::string formatted = alfs::runner::format_build_report(report, true);
    require(formatted.find("Measured 1 SBU baseline: 0h 1m 40s") != std::string::npos &&
                formatted.find("mlfs:package-slow") != std::string::npos &&
                formatted.find("Act Disk") != std::string::npos,
            "Formatted report should include baseline, slowest nodes, and full table.");
}

/// @brief Verifies per-package and maximum peak memory, and the accepted schema versions.
///
/// @return No value.
/// @throws std::runtime_error If peak memory values, formatting, or version checks are wrong.
void test_report_peak_memory()
{
    const TemporaryDirectory temporary;
    const auto options = make_options(temporary.path);
    const auto plan = make_plan({"lfs:small", "lfs:large", "lfs:legacy"});
    nlohmann::json packages = nlohmann::json::object();
    packages["lfs:small"] = {{"status", "completed"}, {"elapsed_seconds", 5}, {"peak_rss_kb", 900}};
    packages["lfs:large"] = {
        {"status", "completed"}, {"elapsed_seconds", 9}, {"peak_rss_kb", 2097152}};
    packages["lfs:legacy"] = {{"status", "completed"}, {"elapsed_seconds", 1}};
    write_checkpoint(options, plan, packages, alfs::runner::kBuildCheckpointVersion);

    const auto report = alfs::runner::generate_build_report(plan, options);
    require(find_entry(report, "lfs:small").peak_rss_kb == 900 &&
                !find_entry(report, "lfs:legacy").peak_rss_kb,
            "Entries should carry their recorded peak memory, if any.");
    require(report.max_peak_rss_kb == 2097152 && report.max_peak_rss_node == "lfs:large",
            "The report should keep the largest peak memory and its node.");
    const std::string formatted = alfs::runner::format_build_report(report, true);
    require(formatted.find("Peak memory (largest process): 2.00 GiB in lfs:large") !=
                    std::string::npos &&
                formatted.find("Peak Mem") != std::string::npos &&
                formatted.find("900 KiB") != std::string::npos,
            "Formatted report should show the maximum and per-package peak memory: " + formatted);
    require(alfs::runner::format_memory_kb(1536) == "1.5 MiB",
            "Memory sizes should use binary units.");

    write_checkpoint(options, plan, packages, 7);
    require(alfs::runner::format_build_report(alfs::runner::generate_build_report(plan, options))
                    .find("Peak memory (largest process): 2.00 GiB") != std::string::npos,
            "Schema-v7 checkpoints should still be read.");
    write_checkpoint(options, plan, nlohmann::json::object(), 7);
    require(alfs::runner::format_build_report(alfs::runner::generate_build_report(plan, options))
                    .find("Peak memory (largest process): not recorded") != std::string::npos,
            "Without measurements the peak memory should be reported as not recorded.");
    write_checkpoint(options, plan, packages, alfs::runner::kBuildCheckpointVersion + 1);
    bool newer_rejected = false;
    try
    {
        (void)alfs::runner::generate_build_report(plan, options);
    }
    catch (const std::runtime_error &)
    {
        newer_rejected = true;
    }
    require(newer_rejected, "A checkpoint from a newer schema should be refused.");
}

/// @brief Verifies report generation when no checkpoint is present.
///
/// @return No value.
/// @throws std::runtime_error If missing checkpoint metrics are not represented safely.
void test_report_without_checkpoint()
{
    const TemporaryDirectory temporary;
    const auto options = make_options(temporary.path);
    const auto plan = make_plan({"lfs:pending"});
    const auto report = alfs::runner::generate_build_report(plan, options);
    require(report.total_count == 1 && report.completed_count == 0 &&
                report.nodes[0].status == "pending" && !report.nodes[0].elapsed_seconds &&
                !report.total_actual_sbu,
            "Missing checkpoint should produce a pending report without actual metrics.");
    require(alfs::runner::format_build_report(report).find("not yet measured") != std::string::npos,
            "Missing checkpoint output should describe the unmeasured baseline.");
}
} // namespace

/// @brief Runs executor-metric and build-report analyzer tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a report assertion fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("executor_records_metrics_and_preserves_resume_hashes",
              test_executor_records_metrics_and_preserves_resume_hashes);
    cases.run("executor_records_failed_package_metrics",
              test_executor_records_failed_package_metrics);
    cases.run("report_calibrates_sbu_and_handles_legacy_entries",
              test_report_calibrates_sbu_and_handles_legacy_entries);
    cases.run("report_without_checkpoint", test_report_without_checkpoint);
    cases.run("report_peak_memory", test_report_peak_memory);
    return cases.finish();
}
