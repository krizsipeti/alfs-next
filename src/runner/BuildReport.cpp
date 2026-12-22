#include "alfs/runner/BuildReport.hpp"

#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildStatus.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::runner
{
namespace
{
/// @brief Reads an optional non-negative integer metric from node state.
///
/// @param state JSON state for one package.
/// @param key Metric field to read.
/// @return Stored integer, or no value for an absent or null field.
/// @throws std::runtime_error If the field is not a valid non-negative integer.
std::optional<std::int64_t> optional_integer(const nlohmann::json &state, std::string_view key)
{
    const auto field = state.find(std::string(key));
    if (field == state.end() || field->is_null())
        return std::nullopt;
    if (!field->is_number_integer())
        throw std::runtime_error("Build report checkpoint field '" + std::string(key) +
                                 "' must be an integer.");
    const std::int64_t value = field->get<std::int64_t>();
    if (value < 0)
        throw std::runtime_error("Build report checkpoint field '" + std::string(key) +
                                 "' cannot be negative.");
    return value;
}

/// @brief Reads an optional finite numeric metric from node state.
///
/// @param state JSON state for one package.
/// @param key Metric field to read.
/// @return Stored number, or no value for an absent or null field.
/// @throws std::runtime_error If the field is not a finite number.
std::optional<double> optional_number(const nlohmann::json &state, std::string_view key)
{
    const auto field = state.find(std::string(key));
    if (field == state.end() || field->is_null())
        return std::nullopt;
    if (!field->is_number())
        throw std::runtime_error("Build report checkpoint field '" + std::string(key) +
                                 "' must be numeric.");
    const double value = field->get<double>();
    if (!std::isfinite(value))
        throw std::runtime_error("Build report checkpoint field '" + std::string(key) +
                                 "' must be finite.");
    return value;
}

/// @brief Formats a duration as hours, minutes, and seconds.
///
/// @param seconds Non-negative wall-clock duration.
/// @return Human-readable Hh Mm Ss representation.
/// @throws None.
std::string format_duration(std::int64_t seconds)
{
    const std::int64_t hours = seconds / 3600;
    const std::int64_t minutes = (seconds % 3600) / 60;
    const std::int64_t remainder = seconds % 60;
    return std::to_string(hours) + "h " + std::to_string(minutes) + "m " +
           std::to_string(remainder) + "s";
}

/// @brief Formats megabytes as MB or GB and optionally displays a signed delta.
///
/// @param megabytes Value in megabytes.
/// @param signed_value Whether to include a plus sign for nonnegative values.
/// @return One-decimal MB or two-decimal GB representation.
/// @throws None.
std::string format_disk_value(double megabytes, bool signed_value)
{
    const bool negative = megabytes < 0.0;
    const double absolute_mb = std::abs(megabytes);
    std::ostringstream output;
    if (signed_value)
        output << (negative ? "-" : "+");
    else if (negative)
        output << "-";
    if (absolute_mb >= 1024.0)
    {
        output << std::fixed << std::setprecision(2) << absolute_mb / 1024.0 << " GB";
    }
    else
    {
        output << std::fixed << std::setprecision(1) << absolute_mb << " MB";
    }
    return output.str();
}

/// @brief Formats a numeric value to a fixed number of decimal places.
///
/// @param value Optional value to render.
/// @param precision Decimal digits shown when a value exists.
/// @return Formatted number or "n/a".
/// @throws None.
std::string format_optional_decimal(const std::optional<double> &value, int precision)
{
    if (!value)
        return "n/a";
    std::ostringstream output;
    output << std::fixed << std::setprecision(precision) << *value;
    return output.str();
}

/// @brief Returns a package status allowed by the build checkpoint schema.
///
/// @param state JSON state for one package.
/// @return completed, failed, building, or pending.
/// @throws std::runtime_error If the status field is invalid or unsupported.
std::string package_status(const nlohmann::json &state)
{
    const auto field = state.find("status");
    if (field == state.end())
        return "pending";
    if (!field->is_string())
        throw std::runtime_error("Build report checkpoint field 'status' must be a string.");
    const std::string status = field->get<std::string>();
    if (status == "completed" || status == "failed" || status == "building" || status == "pending")
        return status;
    throw std::runtime_error("Build report checkpoint has unsupported package status '" + status +
                             "'.");
}

/// @brief Finds the measured time of one SBU: the elapsed time of a completed Binutils pass 1.
///
/// @param plan Build plan whose execution order is searched.
/// @param checkpoint Validated checkpoint with the measured metrics.
/// @param report Report whose measured_sbu_seconds is set when such a time is recorded.
/// @throws std::runtime_error If the Binutils checkpoint entry or its metrics are invalid.
void find_measured_sbu_seconds(const core::BuildPlan &plan, const BuildCheckpoint &checkpoint,
                               BuildReport &report)
{
    for (const std::string &node_id : plan.execution_order)
    {
        if (node_id != "lfs:ch-tools-binutils-pass1" && node_id != "mlfs:ch-tools-binutils-pass1")
            continue;
        const auto state = checkpoint.packages.find(node_id);
        if (state == checkpoint.packages.end())
            continue;
        if (!state->is_object())
            throw std::runtime_error("Build report checkpoint entry for '" + node_id +
                                     "' must be a JSON object.");
        if (package_status(*state) != "completed")
            continue;
        const std::optional<std::int64_t> elapsed = optional_integer(*state, "elapsed_seconds");
        if (elapsed && *elapsed > 0)
        {
            report.measured_sbu_seconds = static_cast<double>(*elapsed);
            break;
        }
    }
}

/// @brief Adds one plan node's report entry and its share of the totals.
///
/// @param node_id Plan node to report.
/// @param plan Build plan holding the node's estimates.
/// @param checkpoint Validated checkpoint with the measured metrics.
/// @param report Report that receives the entry and whose totals, completed count, and peak
///        memory are updated; its measured_sbu_seconds is already set.
/// @throws std::runtime_error If the node's checkpoint entry or a recorded metric is invalid.
void add_report_entry(const std::string &node_id, const core::BuildPlan &plan,
                      const BuildCheckpoint &checkpoint, BuildReport &report)
{
    const core::PackageNode &package = plan.nodes.at(node_id);
    const auto state = checkpoint.packages.find(node_id);
    BuildReportEntry entry;
    entry.node_id = node_id;
    entry.name = package.name;
    entry.estimated_sbu = package.estimated_sbu;
    entry.estimated_disk_mb = package.estimated_disk_mb;
    report.total_estimated_sbu += entry.estimated_sbu;
    report.total_estimated_disk_mb += entry.estimated_disk_mb;

    if (state != checkpoint.packages.end())
    {
        if (!state->is_object())
        {
            throw std::runtime_error("Build report checkpoint entry for '" + node_id +
                                     "' must be a JSON object.");
        }
        entry.status = package_status(*state);
        entry.elapsed_seconds = optional_integer(*state, "elapsed_seconds");
        entry.actual_disk_delta_mb = optional_number(*state, "disk_delta_mb");
        entry.peak_rss_kb = optional_integer(*state, "peak_rss_kb");
    }
    else
    {
        entry.status = "pending";
    }

    if (entry.status == "completed")
        ++report.completed_count;
    if (entry.elapsed_seconds)
    {
        report.total_elapsed_seconds += *entry.elapsed_seconds;
        if (report.measured_sbu_seconds > 0.0)
        {
            entry.actual_sbu =
                static_cast<double>(*entry.elapsed_seconds) / report.measured_sbu_seconds;
            report.total_actual_sbu = report.total_actual_sbu.value_or(0.0) + *entry.actual_sbu;
        }
    }
    if (entry.peak_rss_kb && *entry.peak_rss_kb > report.max_peak_rss_kb.value_or(0))
    {
        report.max_peak_rss_kb = entry.peak_rss_kb;
        report.max_peak_rss_node = node_id;
    }
    if (entry.actual_disk_delta_mb)
    {
        if (!report.total_actual_disk_mb)
            report.total_actual_disk_mb = 0.0;
        *report.total_actual_disk_mb += *entry.actual_disk_delta_mb;
    }
    report.nodes.push_back(std::move(entry));
}
} // namespace

/// @brief Loads a validated checkpoint and compares actual metrics with plan estimates.
///
/// @param plan Build plan whose nodes and global metadata are reported.
/// @param opts Rootfs and logs paths identifying the checkpoint environment.
/// @return Actual-versus-estimated report, with absent optional metrics left unset.
/// @throws std::runtime_error If the checkpoint or any recorded metric is invalid.
BuildReport generate_build_report(const core::BuildPlan &plan, const BuildOptions &opts)
{
    const BuildOptions normalized = normalize_build_options(opts);
    const BuildCheckpoint checkpoint =
        load_build_checkpoint(normalized.log_dir / "build-state.json", normalized.rootfs_dir,
                              normalized.sources_dir, plan);

    BuildReport report;
    report.distro_name = plan.distro_name;
    report.profile = plan.profile;
    report.target_arch = plan.target_arch;
    report.init_system = plan.init_system;
    report.total_count = plan.execution_order.size();

    find_measured_sbu_seconds(plan, checkpoint, report);

    if (report.measured_sbu_seconds > 0.0)
        report.total_actual_sbu = 0.0;

    for (const std::string &node_id : plan.execution_order)
        add_report_entry(node_id, plan, checkpoint, report);

    for (const BuildReportEntry &entry : report.nodes)
    {
        if (entry.elapsed_seconds)
            report.slowest_nodes.push_back(entry);
    }
    std::ranges::stable_sort(
        report.slowest_nodes, [](const BuildReportEntry &left, const BuildReportEntry &right)
        { return left.elapsed_seconds.value_or(0) > right.elapsed_seconds.value_or(0); });
    if (report.slowest_nodes.size() > 10)
        report.slowest_nodes.resize(10);
    return report;
}

std::string format_memory_kb(std::int64_t kib)
{
    std::ostringstream text;
    constexpr std::int64_t kKibPerMib = 1024;
    if (kib < kKibPerMib)
    {
        text << kib << " KiB";
    }
    else if (kib < kKibPerMib * kKibPerMib)
    {
        text << std::fixed << std::setprecision(1) << static_cast<double>(kib) / 1024.0 << " MiB";
    }
    else
    {
        text << std::fixed << std::setprecision(2) << static_cast<double>(kib) / (1024.0 * 1024.0)
             << " GiB";
    }
    return text.str();
}

namespace
{
/// @brief Writes the slowest-packages list of a report.
///
/// @param output Stream receiving the text.
/// @param report Report to format.
/// @throws None.
void write_slowest_nodes(std::ostringstream &output, const BuildReport &report)
{
    output << "\nSlowest packages (top 10):\n";
    if (report.slowest_nodes.empty())
    {
        output << "  (no measured package durations)\n";
        return;
    }
    for (const BuildReportEntry &entry : report.slowest_nodes)
    {
        output << "  " << format_duration(entry.elapsed_seconds.value_or(0)) << "  "
               << entry.node_id;
        if (!entry.name.empty() && entry.name != entry.node_id)
            output << " (" << entry.name << ")";
        if (entry.peak_rss_kb)
            output << ", peak memory " << format_memory_kb(*entry.peak_rss_kb);
        output << "\n";
    }
}

/// @brief Writes the table of every node in execution order.
///
/// @param output Stream receiving the text.
/// @param report Report to format.
/// @throws None.
void write_node_table(std::ostringstream &output, const BuildReport &report)
{
    output << "\n"
           << std::left << std::setw(42) << "Node" << std::setw(12) << "Status" << std::setw(14)
           << "Time" << std::setw(12) << "Est SBU" << std::setw(12) << "Act SBU" << std::setw(15)
           << "Est Disk" << std::setw(15) << "Act Disk"
           << "Peak Mem\n";
    for (const BuildReportEntry &entry : report.nodes)
    {
        output << std::left << std::setw(42) << entry.node_id << std::setw(12) << entry.status
               << std::setw(14)
               << (entry.elapsed_seconds ? format_duration(*entry.elapsed_seconds)
                                         : std::string("n/a"))
               << std::setw(12) << std::fixed << std::setprecision(1) << entry.estimated_sbu
               << std::setw(12) << format_optional_decimal(entry.actual_sbu, 2) << std::setw(15)
               << format_disk_value(entry.estimated_disk_mb, false) << std::setw(15)
               << (entry.actual_disk_delta_mb ? format_disk_value(*entry.actual_disk_delta_mb, true)
                                              : std::string("n/a"))
               << (entry.peak_rss_kb ? format_memory_kb(*entry.peak_rss_kb) : std::string("n/a"))
               << "\n";
    }
}
} // namespace

/// @brief Formats metadata, aggregate metrics, slowest nodes, and an optional full table.
///
/// @param report Report generated from a plan and its checkpoint.
/// @param all_nodes Whether to include every node in execution order.
/// @return Human-readable report text.
/// @throws None.
std::string format_build_report(const BuildReport &report, bool all_nodes)
{
    std::ostringstream output;
    output << "Build report: " << report.distro_name << "\n"
           << "Profile: " << report.profile << " | Target architecture: " << report.target_arch
           << " | Init system: " << report.init_system << "\n";
    if (report.measured_sbu_seconds > 0.0)
    {
        output << "Measured 1 SBU baseline: "
               << format_duration(static_cast<std::int64_t>(report.measured_sbu_seconds)) << "\n";
    }
    else
    {
        output << "Measured 1 SBU baseline: not yet measured\n";
    }

    output << "Completed nodes: " << report.completed_count << " / " << report.total_count << "\n"
           << "Total wall-clock time: " << format_duration(report.total_elapsed_seconds) << "\n"
           << std::fixed << std::setprecision(2)
           << "Estimated vs. actual SBU: " << std::setprecision(1) << report.total_estimated_sbu
           << " vs. "
           << (report.total_actual_sbu ? format_optional_decimal(report.total_actual_sbu, 2)
                                       : std::string("not yet measured"))
           << "\n"
           << "Estimated vs. actual rootfs disk delta: "
           << format_disk_value(report.total_estimated_disk_mb, false) << " vs. "
           << (report.total_actual_disk_mb ? format_disk_value(*report.total_actual_disk_mb, true)
                                           : std::string("not recorded"))
           << "\nPeak memory (largest process): "
           << (report.max_peak_rss_kb
                   ? format_memory_kb(*report.max_peak_rss_kb) + " in " + report.max_peak_rss_node
                   : std::string("not recorded"))
           << "\n";
    write_slowest_nodes(output, report);
    if (all_nodes)
    {
        write_node_table(output, report);
    }
    return output.str();
}
} // namespace alfs::runner
