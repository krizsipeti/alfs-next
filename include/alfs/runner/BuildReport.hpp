#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/Executor.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace alfs::runner
{

/// @brief Stores measured and estimated metrics for one build-plan node.
struct BuildReportEntry
{
    /// @brief Stable content-plan node identifier.
    std::string node_id;
    /// @brief Human-readable package title.
    std::string name;
    /// @brief Checkpoint state: completed, failed, building, or pending.
    std::string status;
    /// @brief Plan estimate in standard build units.
    double estimated_sbu = 0.0;
    /// @brief Measured SBU derived from elapsed time and the calibrated baseline.
    std::optional<double> actual_sbu;
    /// @brief Recorded package wall-clock duration.
    std::optional<std::int64_t> elapsed_seconds;
    /// @brief Plan estimate of installed disk space in megabytes.
    double estimated_disk_mb = 0.0;
    /// @brief Signed rootfs size change, excluding sources, in megabytes.
    std::optional<double> actual_disk_delta_mb;
    /// @brief Peak resident memory of the package's largest process, in KiB
    ///        (unset for schema-v7 checkpoints and packages not built since).
    std::optional<std::int64_t> peak_rss_kb;
};

/// @brief Summarizes actual-versus-estimated build time and rootfs disk changes.
struct BuildReport
{
    /// @brief Distribution and build-target metadata copied from the plan.
    std::string distro_name;
    std::string profile;
    std::string target_arch;
    std::string init_system;
    /// @brief Wall-clock seconds measured for the first completed Binutils pass 1.
    double measured_sbu_seconds = 0.0;
    /// @brief Number of nodes recorded as completed.
    std::size_t completed_count = 0;
    /// @brief Number of nodes in the execution plan.
    std::size_t total_count = 0;
    /// @brief Sum of recorded package durations.
    std::int64_t total_elapsed_seconds = 0;
    /// @brief Sum of plan SBU estimates.
    double total_estimated_sbu = 0.0;
    /// @brief Sum of measured SBU values when a calibration baseline exists.
    std::optional<double> total_actual_sbu;
    /// @brief Sum of plan disk estimates, in megabytes.
    double total_estimated_disk_mb = 0.0;
    /// @brief Sum of recorded signed rootfs deltas, in megabytes, if any exist.
    std::optional<double> total_actual_disk_mb;
    /// @brief Per-node report entries in plan execution order.
    std::vector<BuildReportEntry> nodes;
    /// @brief Largest recorded package peak memory, in KiB, if any was recorded.
    std::optional<std::int64_t> max_peak_rss_kb;
    /// @brief Node that reached @ref max_peak_rss_kb.
    std::string max_peak_rss_node;
    /// @brief Up to ten measured nodes sorted by descending elapsed time.
    std::vector<BuildReportEntry> slowest_nodes;
};

/// @brief Loads a validated checkpoint and compares actual metrics with plan estimates.
///
/// @param plan Build plan whose nodes and global metadata are reported.
/// @param opts Rootfs and logs paths identifying the checkpoint environment.
/// @return Actual-versus-estimated report, with absent optional metrics left unset.
/// @throws std::runtime_error If the checkpoint is invalid or belongs to another environment.
[[nodiscard]] BuildReport generate_build_report(const core::BuildPlan &plan,
                                                const BuildOptions &opts);

/// @brief Formats a memory size given in KiB with a binary unit.
///
/// @param kib Size in kibibytes.
/// @return Text such as `812 KiB`, `512.0 MiB`, or `1.25 GiB`.
/// @throws None.
[[nodiscard]] std::string format_memory_kb(std::int64_t kib);

/// @brief Formats a build report summary and optional complete node table.
///
/// @param report Report generated from a plan and its checkpoint.
/// @param all_nodes Whether to include every node in execution order.
/// @return Human-readable metadata, totals, slowest nodes, and optional table.
/// @throws None.
[[nodiscard]] std::string format_build_report(const BuildReport &report, bool all_nodes = false);

} // namespace alfs::runner
