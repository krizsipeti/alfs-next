#pragma once

#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{

/// @brief Which nodes the status view lists.
enum class StatusFilter : std::uint8_t
{
    /// @brief Only nodes that `build --resume` would build or rebuild.
    Pending,
    /// @brief Every node in plan order.
    All
};

/// @brief One row of the status view.
struct StatusRow
{
    std::string node_id;
    std::string name;
    runner::BuildNodeAction action = runner::BuildNodeAction::Build;
    /// @brief Reasons for the action and grouped-recipe progress, such as `[3/5 units]`.
    std::string detail;
};

/// @brief Returns the icon of a resume action.
/// @param action Node action.
/// @return `✓` for skip (up to date), `·` for build, `↻` for rebuild.
/// @throws None.
[[nodiscard]] std::string_view status_action_icon(runner::BuildNodeAction action);

/// @brief Lists the rows of the status view.
/// @param report Status report of `status`.
/// @param filter Which nodes to list.
/// @return Rows in plan order.
/// @throws None.
[[nodiscard]] std::vector<StatusRow> status_rows(const runner::BuildStatusReport &report,
                                                 StatusFilter filter);

/// @brief Chooses the first filter of a new status view.
/// @param report Status report of `status`.
/// @return `Pending` when some node is to be built, otherwise `All`.
/// @throws None.
[[nodiscard]] StatusFilter initial_status_filter(const runner::BuildStatusReport &report);

/// @brief Order of the report view.
enum class ReportSort : std::uint8_t
{
    /// @brief Plan execution order.
    PlanOrder,
    /// @brief Longest measured time first.
    Elapsed,
    /// @brief Largest peak memory first.
    PeakMemory,
    /// @brief Largest measured-to-estimated SBU ratio first.
    SbuRatio,
    /// @brief Largest rootfs growth first.
    DiskDelta
};

/// @brief Returns the next order, wrapping after the last.
/// @param sort Current order.
/// @return Next order.
/// @throws None.
[[nodiscard]] ReportSort next_report_sort(ReportSort sort);

/// @brief Names an order for the view's footer.
/// @param sort Order.
/// @return Short label, such as `time`.
/// @throws None.
[[nodiscard]] std::string_view report_sort_label(ReportSort sort);

/// @brief Returns the icon of a checkpoint state in the report.
/// @param status `completed`, `failed`, `building`, or anything else (pending).
/// @return `✓`, `✗`, `▶`, or `·`.
/// @throws None.
[[nodiscard]] std::string_view report_status_icon(std::string_view status);

/// @brief Divides the measured SBU of a node by its estimate.
/// @param entry Report entry.
/// @return The ratio, or nothing without a measurement or a positive estimate.
/// @throws None.
[[nodiscard]] std::optional<double> sbu_ratio(const runner::BuildReportEntry &entry);

/// @brief Lists the rows of the report view.
/// @param report Build report of `report`.
/// @param sort Order; nodes without the sorted value follow in plan order.
/// @param measured_only Whether to list only nodes with a recorded time.
/// @return Rows.
/// @throws None.
[[nodiscard]] std::vector<runner::BuildReportEntry>
report_rows(const runner::BuildReport &report, ReportSort sort, bool measured_only);

/// @brief Formats a size in megabytes for the views.
/// @param megabytes Size; may be negative for a shrinking rootfs.
/// @param sign Whether to write `+` before a positive value.
/// @return Text such as `512 MB`, `+1.4 GB`, or `-3 MB`.
/// @throws None.
[[nodiscard]] std::string format_size_mb(double megabytes, bool sign = false);

/// @brief Moves the first shown row so that the cursor stays visible.
/// @param cursor Selected row.
/// @param first First row shown now.
/// @param rows Rows the view has room for (at least 1).
/// @return New first row.
/// @throws None.
[[nodiscard]] std::size_t scroll_to_cursor(std::size_t cursor, std::size_t first, std::size_t rows);

/// @brief Finds the value of an option in a recorded command line.
/// @param argv Program and arguments, such as the `argv` of a `build_started` build.
/// @param name Long option name without dashes, such as `plan`.
/// @param short_flag Short flag, or `'\0'`.
/// @return The value of the last `--name VALUE`, `--name=VALUE`, or `-f VALUE`, or nothing.
/// @throws None.
[[nodiscard]] std::optional<std::string>
command_option_value(const std::vector<std::string> &argv, std::string_view name, char short_flag);

} // namespace alfs::tui
