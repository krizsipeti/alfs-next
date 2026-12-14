#include "alfs/tui/ReportViews.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iomanip>
#include <sstream>

namespace alfs::tui
{

namespace
{
/// @brief Builds the detail text of a status row.
/// @param node Node status.
/// @return Reasons joined with `; ` and grouped-recipe progress.
/// @throws None.
std::string status_detail(const runner::BuildNodeStatus &node)
{
    std::string detail;
    for (const std::string &reason : node.reasons)
    {
        detail += (detail.empty() ? "" : "; ") + reason;
    }
    if (node.has_resume_units)
    {
        detail += (detail.empty() ? "[" : " [") + std::to_string(node.completed_units) + "/" +
                  std::to_string(node.total_units) + " units]";
    }
    return detail;
}

/// @brief Returns the value a report order compares, larger first.
/// @param entry Report entry.
/// @param sort Order other than `PlanOrder`.
/// @return The value, or nothing when the entry has none.
/// @throws None.
std::optional<double> sort_value(const runner::BuildReportEntry &entry, ReportSort sort)
{
    switch (sort)
    {
    case ReportSort::Elapsed:
        return entry.elapsed_seconds ? std::optional<double>(*entry.elapsed_seconds) : std::nullopt;
    case ReportSort::PeakMemory:
        return entry.peak_rss_kb ? std::optional<double>(*entry.peak_rss_kb) : std::nullopt;
    case ReportSort::SbuRatio:
        return sbu_ratio(entry);
    case ReportSort::DiskDelta:
        return entry.actual_disk_delta_mb;
    case ReportSort::PlanOrder:
        break;
    }
    return std::nullopt;
}
} // namespace

std::string_view status_action_icon(runner::BuildNodeAction action)
{
    switch (action)
    {
    case runner::BuildNodeAction::Skip:
        return "✓";
    case runner::BuildNodeAction::Rebuild:
        return "↻";
    case runner::BuildNodeAction::Build:
        break;
    }
    return "·";
}

std::vector<StatusRow> status_rows(const runner::BuildStatusReport &report, StatusFilter filter)
{
    std::vector<StatusRow> rows;
    for (const runner::BuildNodeStatus &node : report.nodes)
    {
        if (filter == StatusFilter::Pending && node.action == runner::BuildNodeAction::Skip)
        {
            continue;
        }
        rows.push_back({.node_id = node.node_id,
                        .name = node.name,
                        .action = node.action,
                        .detail = status_detail(node)});
    }
    return rows;
}

StatusFilter initial_status_filter(const runner::BuildStatusReport &report)
{
    return report.build_count + report.rebuild_count > 0 ? StatusFilter::Pending
                                                         : StatusFilter::All;
}

ReportSort next_report_sort(ReportSort sort)
{
    switch (sort)
    {
    case ReportSort::PlanOrder:
        return ReportSort::Elapsed;
    case ReportSort::Elapsed:
        return ReportSort::PeakMemory;
    case ReportSort::PeakMemory:
        return ReportSort::SbuRatio;
    case ReportSort::SbuRatio:
        return ReportSort::DiskDelta;
    case ReportSort::DiskDelta:
        break;
    }
    return ReportSort::PlanOrder;
}

std::string_view report_sort_label(ReportSort sort)
{
    switch (sort)
    {
    case ReportSort::Elapsed:
        return "time";
    case ReportSort::PeakMemory:
        return "peak memory";
    case ReportSort::SbuRatio:
        return "SBU over estimate";
    case ReportSort::DiskDelta:
        return "disk growth";
    case ReportSort::PlanOrder:
        break;
    }
    return "plan order";
}

std::string_view report_status_icon(std::string_view status)
{
    if (status == "completed")
    {
        return "✓";
    }
    if (status == "failed")
    {
        return "✗";
    }
    if (status == "building")
    {
        return "▶";
    }
    return "·";
}

std::optional<double> sbu_ratio(const runner::BuildReportEntry &entry)
{
    if (!entry.actual_sbu || entry.estimated_sbu <= 0.0)
    {
        return std::nullopt;
    }
    return *entry.actual_sbu / entry.estimated_sbu;
}

std::vector<runner::BuildReportEntry> report_rows(const runner::BuildReport &report,
                                                  ReportSort sort, bool measured_only)
{
    std::vector<runner::BuildReportEntry> rows;
    for (const runner::BuildReportEntry &entry : report.nodes)
    {
        if (!measured_only || entry.elapsed_seconds)
        {
            rows.push_back(entry);
        }
    }
    if (sort != ReportSort::PlanOrder)
    {
        std::ranges::stable_sort(rows, std::greater<>{},
                                 [sort](const runner::BuildReportEntry &entry)
                                 {
                                     const std::optional<double> value = sort_value(entry, sort);
                                     return value ? *value : -HUGE_VAL;
                                 });
    }
    return rows;
}

std::string format_size_mb(double megabytes, bool sign)
{
    constexpr double kGigabyte = 1024.0;
    const double magnitude = std::fabs(megabytes);
    std::ostringstream stream;
    stream << std::fixed;
    if (magnitude >= kGigabyte)
    {
        stream << std::setprecision(1) << magnitude / kGigabyte << " GB";
    }
    else
    {
        stream << std::setprecision(0) << magnitude << " MB";
    }
    std::string text = stream.str();
    if (text == "0 MB")
    {
        return text;
    }
    if (megabytes < 0.0)
    {
        return "-" + text;
    }
    return sign ? "+" + text : text;
}

std::size_t scroll_to_cursor(std::size_t cursor, std::size_t first, std::size_t rows)
{
    rows = std::max<std::size_t>(rows, 1);
    if (cursor < first)
    {
        return cursor;
    }
    if (cursor >= first + rows)
    {
        return cursor - rows + 1;
    }
    return first;
}

std::optional<std::string> command_option_value(const std::vector<std::string> &argv,
                                                std::string_view name, char short_flag)
{
    const std::string long_name = "--" + std::string(name);
    const std::string short_name =
        short_flag == '\0' ? std::string{} : std::string{'-', short_flag};
    std::optional<std::string> value;
    for (std::size_t index = 1; index < argv.size(); ++index)
    {
        const std::string &argument = argv[index];
        if ((argument == long_name || (!short_name.empty() && argument == short_name)) &&
            index + 1 < argv.size())
        {
            value = argv[++index];
        }
        else if (argument.starts_with(long_name + "="))
        {
            value = argument.substr(long_name.size() + 1);
        }
    }
    return value;
}

} // namespace alfs::tui
