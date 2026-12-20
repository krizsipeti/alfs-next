#include "alfs/runner/ReportJson.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace alfs::runner
{

namespace
{
using nlohmann::json;

/// @brief Reads a string field.
/// @param object JSON object.
/// @param key Field name.
/// @return The string, or empty when missing or not a string.
/// @throws None.
std::string text_of(const json &object, const char *key)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

/// @brief Reads a boolean field.
/// @param object JSON object.
/// @param key Field name.
/// @return The value, or false when missing or not a boolean.
/// @throws None.
bool flag_of(const json &object, const char *key)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_boolean() && found->get<bool>();
}

/// @brief Reads a number field.
/// @param object JSON object.
/// @param key Field name.
/// @return The value, or nothing when missing, `null`, or not a number.
/// @throws None.
std::optional<double> number_of(const json &object, const char *key)
{
    const auto found = object.find(key);
    if (found == object.end() || !found->is_number())
    {
        return std::nullopt;
    }
    return found->get<double>();
}

/// @brief Reads a whole-number field.
/// @param object JSON object.
/// @param key Field name.
/// @return The value, or nothing when missing, `null`, or not an integer.
/// @throws None.
std::optional<std::int64_t> integer_of(const json &object, const char *key)
{
    const auto found = object.find(key);
    if (found == object.end() || !found->is_number_integer())
    {
        return std::nullopt;
    }
    return found->get<std::int64_t>();
}

/// @brief Reads a non-negative count field.
/// @param object JSON object.
/// @param key Field name.
/// @return The count, or 0 when missing or negative.
/// @throws None.
std::size_t count_of(const json &object, const char *key)
{
    const std::int64_t value = integer_of(object, key).value_or(0);
    return value > 0 ? static_cast<std::size_t>(value) : 0;
}

/// @brief Writes an optional value as itself or `null`.
/// @param value Optional value.
/// @return JSON value.
/// @throws None.
template <typename T>
json optional_json(const std::optional<T> &value)
{
    return value ? json(*value) : json(nullptr);
}

/// @brief Returns an array field, or an empty array.
/// @param object JSON object.
/// @param key Field name.
/// @return The array, or an empty one when missing or not an array.
/// @throws None.
json array_of(const json &object, const char *key)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_array() ? *found : json::array();
}

/// @brief Converts one status node.
/// @param node Node status.
/// @return JSON object.
/// @throws None.
json status_node_to_json(const BuildNodeStatus &node)
{
    json result = {{"id", node.node_id},
                   {"name", node.name},
                   {"action", build_node_action_name(node.action)},
                   {"reasons", node.reasons}};
    if (node.has_resume_units)
    {
        result["completed_units"] = node.completed_units;
        result["total_units"] = node.total_units;
    }
    return result;
}

/// @brief Reads one status node.
/// @param object JSON object of the node.
/// @return Node status.
/// @throws None.
BuildNodeStatus status_node_from_json(const json &object)
{
    BuildNodeStatus node;
    node.node_id = text_of(object, "id");
    node.name = text_of(object, "name");
    node.action =
        parse_build_node_action(text_of(object, "action")).value_or(BuildNodeAction::Build);
    for (const json &reason : array_of(object, "reasons"))
    {
        if (reason.is_string())
        {
            node.reasons.push_back(reason.get<std::string>());
        }
    }
    node.has_resume_units = object.contains("total_units");
    node.completed_units = count_of(object, "completed_units");
    node.total_units = count_of(object, "total_units");
    return node;
}

/// @brief Converts one report entry.
/// @param entry Report entry.
/// @return JSON object.
/// @throws None.
json report_entry_to_json(const BuildReportEntry &entry)
{
    return {{"id", entry.node_id},
            {"name", entry.name},
            {"status", entry.status},
            {"estimated_sbu", entry.estimated_sbu},
            {"actual_sbu", optional_json(entry.actual_sbu)},
            {"elapsed_seconds", optional_json(entry.elapsed_seconds)},
            {"estimated_disk_mb", entry.estimated_disk_mb},
            {"actual_disk_delta_mb", optional_json(entry.actual_disk_delta_mb)},
            {"peak_rss_kb", optional_json(entry.peak_rss_kb)}};
}

/// @brief Reads one report entry.
/// @param object JSON object of the entry.
/// @return Report entry.
/// @throws None.
BuildReportEntry report_entry_from_json(const json &object)
{
    BuildReportEntry entry;
    entry.node_id = text_of(object, "id");
    entry.name = text_of(object, "name");
    entry.status = text_of(object, "status");
    entry.estimated_sbu = number_of(object, "estimated_sbu").value_or(0.0);
    entry.actual_sbu = number_of(object, "actual_sbu");
    entry.elapsed_seconds = integer_of(object, "elapsed_seconds");
    entry.estimated_disk_mb = number_of(object, "estimated_disk_mb").value_or(0.0);
    entry.actual_disk_delta_mb = number_of(object, "actual_disk_delta_mb");
    entry.peak_rss_kb = integer_of(object, "peak_rss_kb");
    return entry;
}

/// @brief Reads an array of report entries.
/// @param object Report object.
/// @param key Field name of the array.
/// @return Entries; objects only.
/// @throws None.
std::vector<BuildReportEntry> report_entries_of(const json &object, const char *key)
{
    std::vector<BuildReportEntry> entries;
    for (const json &entry : array_of(object, key))
    {
        if (entry.is_object())
        {
            entries.push_back(report_entry_from_json(entry));
        }
    }
    return entries;
}
} // namespace

std::string_view build_node_action_name(BuildNodeAction action)
{
    switch (action)
    {
    case BuildNodeAction::Skip:
        return "skip";
    case BuildNodeAction::Rebuild:
        return "rebuild";
    case BuildNodeAction::Build:
        break;
    }
    return "build";
}

std::optional<BuildNodeAction> parse_build_node_action(std::string_view name)
{
    if (name == "skip")
    {
        return BuildNodeAction::Skip;
    }
    if (name == "build")
    {
        return BuildNodeAction::Build;
    }
    if (name == "rebuild")
    {
        return BuildNodeAction::Rebuild;
    }
    return std::nullopt;
}

json build_status_to_json(const BuildStatusReport &report)
{
    json nodes = json::array();
    for (const BuildNodeStatus &node : report.nodes)
    {
        nodes.push_back(status_node_to_json(node));
    }
    return {{"distro_name", report.distro_name},
            {"profile", report.profile},
            {"target_arch", report.target_arch},
            {"init_system", report.init_system},
            {"checkpoint_exists", report.checkpoint_exists},
            {"host_requirements_passed", report.host_requirements_passed},
            {"bootstrap_completed", report.bootstrap_completed},
            {"chroot_setup_completed", report.chroot_setup_completed},
            {"system_config_completed", report.system_config_completed},
            {"system_config_reconciliation", report.system_config_reconciliation},
            {"total", report.total},
            {"skip_count", report.skip_count},
            {"build_count", report.build_count},
            {"rebuild_count", report.rebuild_count},
            {"total_estimated_sbu", report.total_estimated_sbu},
            {"remaining_estimated_sbu", report.remaining_estimated_sbu},
            {"total_estimated_disk_mb", report.total_estimated_disk_mb},
            {"remaining_estimated_disk_mb", report.remaining_estimated_disk_mb},
            {"next_node", report.next_node_id},
            {"nodes", std::move(nodes)}};
}

BuildStatusReport build_status_from_json(const json &object)
{
    BuildStatusReport report;
    if (!object.is_object())
    {
        return report;
    }
    report.distro_name = text_of(object, "distro_name");
    report.profile = text_of(object, "profile");
    report.target_arch = text_of(object, "target_arch");
    report.init_system = text_of(object, "init_system");
    report.checkpoint_exists = flag_of(object, "checkpoint_exists");
    report.host_requirements_passed = flag_of(object, "host_requirements_passed");
    report.bootstrap_completed = flag_of(object, "bootstrap_completed");
    report.chroot_setup_completed = flag_of(object, "chroot_setup_completed");
    report.system_config_completed = flag_of(object, "system_config_completed");
    report.system_config_reconciliation = text_of(object, "system_config_reconciliation");
    report.total = count_of(object, "total");
    report.skip_count = count_of(object, "skip_count");
    report.build_count = count_of(object, "build_count");
    report.rebuild_count = count_of(object, "rebuild_count");
    report.total_estimated_sbu = number_of(object, "total_estimated_sbu").value_or(0.0);
    report.remaining_estimated_sbu = number_of(object, "remaining_estimated_sbu").value_or(0.0);
    report.total_estimated_disk_mb = number_of(object, "total_estimated_disk_mb").value_or(0.0);
    report.remaining_estimated_disk_mb =
        number_of(object, "remaining_estimated_disk_mb").value_or(0.0);
    report.next_node_id = text_of(object, "next_node");
    for (const json &node : array_of(object, "nodes"))
    {
        if (node.is_object())
        {
            report.nodes.push_back(status_node_from_json(node));
        }
    }
    return report;
}

json build_report_to_json(const BuildReport &report)
{
    json nodes = json::array();
    for (const BuildReportEntry &entry : report.nodes)
    {
        nodes.push_back(report_entry_to_json(entry));
    }
    json slowest = json::array();
    for (const BuildReportEntry &entry : report.slowest_nodes)
    {
        slowest.push_back(report_entry_to_json(entry));
    }
    return {{"distro_name", report.distro_name},
            {"profile", report.profile},
            {"target_arch", report.target_arch},
            {"init_system", report.init_system},
            {"measured_sbu_seconds", report.measured_sbu_seconds},
            {"completed_count", report.completed_count},
            {"total_count", report.total_count},
            {"total_elapsed_seconds", report.total_elapsed_seconds},
            {"total_estimated_sbu", report.total_estimated_sbu},
            {"total_actual_sbu", optional_json(report.total_actual_sbu)},
            {"total_estimated_disk_mb", report.total_estimated_disk_mb},
            {"total_actual_disk_mb", optional_json(report.total_actual_disk_mb)},
            {"max_peak_rss_kb", optional_json(report.max_peak_rss_kb)},
            {"max_peak_rss_node", report.max_peak_rss_node},
            {"nodes", std::move(nodes)},
            {"slowest_nodes", std::move(slowest)}};
}

BuildReport build_report_from_json(const json &object)
{
    BuildReport report;
    if (!object.is_object())
    {
        return report;
    }
    report.distro_name = text_of(object, "distro_name");
    report.profile = text_of(object, "profile");
    report.target_arch = text_of(object, "target_arch");
    report.init_system = text_of(object, "init_system");
    report.measured_sbu_seconds = number_of(object, "measured_sbu_seconds").value_or(0.0);
    report.completed_count = count_of(object, "completed_count");
    report.total_count = count_of(object, "total_count");
    report.total_elapsed_seconds = integer_of(object, "total_elapsed_seconds").value_or(0);
    report.total_estimated_sbu = number_of(object, "total_estimated_sbu").value_or(0.0);
    report.total_actual_sbu = number_of(object, "total_actual_sbu");
    report.total_estimated_disk_mb = number_of(object, "total_estimated_disk_mb").value_or(0.0);
    report.total_actual_disk_mb = number_of(object, "total_actual_disk_mb");
    report.max_peak_rss_kb = integer_of(object, "max_peak_rss_kb");
    report.max_peak_rss_node = text_of(object, "max_peak_rss_node");
    report.nodes = report_entries_of(object, "nodes");
    report.slowest_nodes = report_entries_of(object, "slowest_nodes");
    return report;
}

} // namespace alfs::runner
