// Status and report views of the Commands tab: the `build_status` and `build_report` events of
// `status` and `report` shown as tables.
#include "alfs/runner/BuildProgress.hpp"
#include "alfs/runner/ReportJson.hpp"

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "BuildDashboard.hpp"
#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Rows of the status and report views above their tables.
constexpr int kViewHeaderRows = 5;
/// @brief Width of the node-ID column.
constexpr int kNodeColumnWidth = 30;

/// @brief Formats a number with one decimal.
/// @param value Number.
/// @return Text such as `1.5`.
/// @throws None.
std::string one_decimal(double value)
{
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(1) << value;
    return stream.str();
}

/// @brief Draws a text in a column of fixed width.
/// @param value Text; clipped to the width.
/// @param width Columns.
/// @param right Whether to align it to the right.
/// @return Column element.
/// @throws None.
Element cell(const std::string &value, int width, bool right = false)
{
    const Element content = right ? hbox({filler(), text(value + " ")}) : text(value);
    return content | size(WIDTH, EQUAL, width);
}

/// @brief Draws a setup phase of the status view.
/// @param label Phase name.
/// @param done Whether the checkpoint records it.
/// @return `✓ label` in green or `· label` dimmed.
/// @throws None.
Element phase(const std::string &label, bool done)
{
    return done ? text("✓ " + label + "   ") | color(Color::GreenLight)
                : text("· " + label + "   ") | dim;
}

/// @brief Colours a resume action.
/// @param action Node action.
/// @return Green for up to date, yellow for rebuild, the default for build.
/// @throws None.
Decorator action_color(runner::BuildNodeAction action)
{
    switch (action)
    {
    case runner::BuildNodeAction::Skip:
        return color(Color::GreenLight);
    case runner::BuildNodeAction::Rebuild:
        return color(Color::Yellow);
    case runner::BuildNodeAction::Build:
        break;
    }
    return nothing;
}

/// @brief Colours the measured-to-estimated SBU ratio.
/// @param ratio Ratio, if measured.
/// @return Red above 1.5, yellow above 1.1, green below 0.9, otherwise the default.
/// @throws None.
Decorator ratio_color(std::optional<double> ratio)
{
    constexpr double kFar = 1.5;
    constexpr double kOver = 1.1;
    constexpr double kUnder = 0.9;
    if (!ratio)
    {
        return dim;
    }
    if (*ratio > kFar)
    {
        return color(Color::RedLight);
    }
    if (*ratio > kOver)
    {
        return color(Color::Yellow);
    }
    return *ratio < kUnder ? color(Color::GreenLight) : nothing;
}

/// @brief Draws the metadata line shared by both views.
/// @param title `Build status` or `Build report`.
/// @param distro Distribution name.
/// @param profile Profile, architecture, and init system joined.
/// @return Title row.
/// @throws None.
Element title_row(const std::string &title, const std::string &distro, const std::string &profile)
{
    return hbox({text(" " + title + ": ") | bold | color(kMcLightCyan), text(distro) | bold,
                 text("   " + profile) | dim});
}

/// @brief Draws one row of the report table.
/// @param entry Report entry.
/// @return Row element.
/// @throws None.
Element report_row(const runner::BuildReportEntry &entry)
{
    constexpr int kNumber = 9;
    const std::optional<double> ratio = sbu_ratio(entry);
    const std::string icon(report_status_icon(entry.status));
    Element icon_element = text(" " + icon + " ");
    if (entry.status == "failed")
    {
        icon_element = icon_element | color(Color::RedLight);
    }
    else if (entry.status == "completed")
    {
        icon_element = icon_element | color(Color::GreenLight);
    }
    return hbox(
        {icon_element, cell(entry.node_id, kNodeColumnWidth),
         cell(one_decimal(entry.estimated_sbu), kNumber, true),
         cell(entry.actual_sbu ? one_decimal(*entry.actual_sbu) : "-", kNumber, true),
         cell(ratio ? one_decimal(*ratio) + "x" : "-", kNumber - 2, true) | ratio_color(ratio),
         cell(entry.elapsed_seconds ? runner::format_clock(*entry.elapsed_seconds) : "-", kNumber,
              true),
         cell(format_size_mb(entry.estimated_disk_mb), kNumber + 1, true),
         cell(entry.actual_disk_delta_mb ? format_size_mb(*entry.actual_disk_delta_mb, true) : "-",
              kNumber + 1, true),
         cell(entry.peak_rss_kb ? runner::format_memory_kb(*entry.peak_rss_kb) : "-", kNumber + 2,
              true)});
}

/// @brief Draws the column titles of the report table.
/// @return Header row.
/// @throws None.
Element report_columns()
{
    constexpr int kNumber = 9;
    return hbox({text("   "), cell("Package", kNodeColumnWidth), cell("Est SBU", kNumber, true),
                 cell("SBU", kNumber, true), cell("Ratio", kNumber - 2, true),
                 cell("Time", kNumber, true), cell("Est disk", kNumber + 1, true),
                 cell("Disk +/-", kNumber + 1, true), cell("Peak mem", kNumber + 2, true)}) |
           bold | color(kMcLightCyan);
}
} // namespace

/// @brief Reads the `build_status` or `build_report` event of the finished job into its view.
/// @return True when the job wrote one of them.
/// @throws None.
bool CommandsPage::load_result_view()
{
    status_view_.reset();
    report_view_.reset();
    const auto report_of = [](const nlohmann::json &event)
    {
        return event.contains("report") ? event.at("report") : nlohmann::json::object();
    };
    if (const std::optional<nlohmann::json> event = job_->last_event("build_status"))
    {
        status_view_ = runner::build_status_from_json(report_of(*event));
        status_filter_ = initial_status_filter(*status_view_);
    }
    else if (const std::optional<nlohmann::json> report = job_->last_event("build_report"))
    {
        report_view_ = runner::build_report_from_json(report_of(*report));
    }
    return status_view_ || report_view_;
}

/// @brief Tells whether the last run has a summary, status, or report view.
/// @return True when `Tab` can switch to a view.
/// @throws None.
bool CommandsPage::has_result_view() const
{
    return status_view_ || report_view_ || (job_ && job_->last_event("summary"));
}

/// @brief Names the view of the last run for the key hints.
/// @return `Status`, `Report`, or `Summary`.
/// @throws None.
std::string CommandsPage::result_view_name() const
{
    if (status_view_)
    {
        return "Status";
    }
    return report_view_ ? "Report" : "Summary";
}

/// @brief Renders the view of the last run between the output header and the footer.
/// @param rows Rows available.
/// @return The status, report, or summary view.
/// @throws None.
Element CommandsPage::render_result_view(int rows)
{
    if (status_view_)
    {
        return render_status_view(rows);
    }
    if (report_view_)
    {
        return render_report_view(rows);
    }
    return render_summary(rows);
}

/// @brief Renders the rows of a view's table around the cursor.
/// @param rows Every row of the table.
/// @param height Rows available for the table.
/// @return Visible rows, the selected one inverted.
/// @throws None.
Element CommandsPage::render_view_rows(Elements rows, int height)
{
    view_rows_ = static_cast<std::size_t>(std::max(1, height));
    view_cursor_ = rows.empty() ? 0 : std::min(view_cursor_, rows.size() - 1);
    view_first_ = scroll_to_cursor(view_cursor_, view_first_, view_rows_);
    Elements visible;
    for (std::size_t index = view_first_; index < rows.size() && visible.size() < view_rows_;
         ++index)
    {
        visible.push_back(index == view_cursor_ ? rows[index] | inverted : rows[index]);
    }
    if (rows.empty())
    {
        visible.push_back(text("   No packages to show; f shows all of them.") | dim);
    }
    return vbox(std::move(visible)) | size(HEIGHT, EQUAL, std::max(1, height));
}

/// @brief Renders the status view: setup phases, counts, remaining work, and the node table.
/// @param rows Rows available.
/// @return Status view.
/// @throws None.
Element CommandsPage::render_status_view(int rows)
{
    if (!status_view_)
    {
        return emptyElement();
    }
    const runner::BuildStatusReport &report = *status_view_;
    if (!report.system_config_reconciliation.empty())
    {
        return vbox({text("System configuration: reconciliation required") | bold,
                     paragraph(report.system_config_reconciliation),
                     text("Resume blocked; package predictions unavailable.")});
    }
    const std::string next =
        report.next_node_id.empty() ? "none, everything is up to date" : report.next_node_id;
    Element header =
        vbox({title_row("Build status", report.distro_name,
                        report.profile + " · " + report.target_arch + " · " + report.init_system),
              hbox({text(report.checkpoint_exists ? " Checkpoint  " : " No checkpoint yet  "),
                    phase("Host requirements", report.host_requirements_passed),
                    phase("Bootstrap", report.bootstrap_completed),
                    phase("Chroot setup", report.chroot_setup_completed),
                    phase("System configuration", report.system_config_completed)}),
              hbox({text(" " + std::to_string(report.total) + " packages: "),
                    text("✓ " + std::to_string(report.skip_count) + " up to date") |
                        color(Color::GreenLight),
                    text("   · " + std::to_string(report.build_count) + " to build"),
                    text("   ↻ " + std::to_string(report.rebuild_count) + " to rebuild") |
                        color(Color::Yellow)}),
              text(" Remaining ~" + one_decimal(report.remaining_estimated_sbu) + " of " +
                   one_decimal(report.total_estimated_sbu) + " SBU, " +
                   format_size_mb(report.remaining_estimated_disk_mb) + " of " +
                   format_size_mb(report.total_estimated_disk_mb) + " disk   Next: " + next),
              separator() | color(kMcBorder)});
    Elements table;
    for (const StatusRow &row : status_rows(report, status_filter_))
    {
        const std::string name = row.name == row.node_id ? std::string{} : row.name;
        table.push_back(
            hbox({text(" " + std::string(status_action_icon(row.action)) + " ") |
                      action_color(row.action),
                  cell(std::string(runner::build_node_action_name(row.action)), 9),
                  cell(row.node_id, kNodeColumnWidth), cell(name, 24), text(row.detail) | dim}));
    }
    return vbox({std::move(header), render_view_rows(std::move(table), rows - kViewHeaderRows)});
}

/// @brief Renders the report view: totals, peak memory, and the sortable node table.
/// @param rows Rows available.
/// @return Report view.
/// @throws None.
Element CommandsPage::render_report_view(int rows)
{
    if (!report_view_)
    {
        return emptyElement();
    }
    const runner::BuildReport &report = *report_view_;
    const std::string baseline =
        report.measured_sbu_seconds > 0.0
            ? "1 SBU = " +
                  runner::format_clock(static_cast<std::int64_t>(report.measured_sbu_seconds))
            : "1 SBU not measured yet";
    std::string peak = "Peak memory: not recorded";
    if (report.max_peak_rss_kb)
    {
        peak = "Peak memory: " + runner::format_memory_kb(*report.max_peak_rss_kb) + " (" +
               report.max_peak_rss_node + ")";
    }
    const std::string actual_sbu =
        report.total_actual_sbu ? one_decimal(*report.total_actual_sbu) : "-";
    const std::string actual_disk =
        report.total_actual_disk_mb ? format_size_mb(*report.total_actual_disk_mb, true) : "-";
    Element header = vbox(
        {title_row("Build report", report.distro_name,
                   report.profile + " · " + report.target_arch + " · " + report.init_system),
         text(" Completed " + std::to_string(report.completed_count) + " of " +
              std::to_string(report.total_count) + "   total time " +
              runner::format_clock(report.total_elapsed_seconds) + "   " + baseline),
         text(" SBU estimated " + one_decimal(report.total_estimated_sbu) + ", measured " +
              actual_sbu + "   Disk estimated " + format_size_mb(report.total_estimated_disk_mb) +
              ", measured " + actual_disk + "   " + peak),
         separator() | color(kMcBorder), report_columns()});
    Elements table;
    for (const runner::BuildReportEntry &entry :
         report_rows(report, report_sort_, report_measured_only_))
    {
        table.push_back(report_row(entry));
    }
    return vbox({std::move(header), render_view_rows(std::move(table), rows - kViewHeaderRows)});
}

/// @brief Renders the footer of the status, report, or summary view.
/// @return Footer row with the filter, the order, and the row position.
/// @throws None.
Element CommandsPage::render_result_footer() const
{
    std::string left;
    if (status_view_)
    {
        left = status_filter_ == StatusFilter::Pending ? " Packages to build (f: all)"
                                                       : " All packages (f: only to build)";
    }
    else if (report_view_)
    {
        left =
            " Sorted by " + std::string(report_sort_label(report_sort_)) + " (o)   " +
            (report_measured_only_ ? "measured packages (f: all)" : "all packages (f: measured)");
    }
    else
    {
        left = " Summary of the run";
    }
    const std::size_t count = view_row_count();
    std::string position = status_view_ || report_view_
                               ? std::to_string(count == 0 ? 0 : view_cursor_ + 1) + " of " +
                                     std::to_string(count) + "   "
                               : std::string{};
    if (!status_view_ && !report_view_ && !summary_position_.empty())
    {
        position = summary_position_ + "   ";
    }
    return hbox({text(left) | color(kMcLightCyan), filler(),
                 text(position + "Tab shows the output ") | dim});
}

/// @brief Returns the key hints of the status, report, or summary view.
/// @return Key and description pairs.
/// @throws None.
std::vector<std::pair<std::string, std::string>> CommandsPage::result_key_hints() const
{
    if (!status_view_ && !report_view_)
    {
        return {{"Up/Down", "Scroll"},
                {"PgUp/PgDn", "Page"},
                {"Tab", "Output"},
                {"Esc", "Back to form"}};
    }
    std::vector<std::pair<std::string, std::string>> hints = {
        {"Up/Down", "Package"}, {"Enter/l", "Open log"}, {"f", "Filter"},
        {"r", "Refresh"},       {"Tab", "Output"},       {"Esc", "Back to form"}};
    if (report_view_)
    {
        hints.insert(hints.begin() + 3, {"o", "Sort"});
    }
    return hints;
}

/// @brief Counts the rows of the shown table.
/// @return Rows of the status or report table; 0 without one.
/// @throws None.
std::size_t CommandsPage::view_row_count() const
{
    if (status_view_)
    {
        return status_rows(*status_view_, status_filter_).size();
    }
    if (report_view_)
    {
        return report_rows(*report_view_, report_sort_, report_measured_only_).size();
    }
    return 0;
}

/// @brief Returns the node of the selected row.
/// @return Node ID, or nothing when the table is empty.
/// @throws None.
std::optional<std::string> CommandsPage::view_selected_node() const
{
    if (status_view_)
    {
        const std::vector<StatusRow> rows = status_rows(*status_view_, status_filter_);
        return view_cursor_ < rows.size() ? std::optional(rows[view_cursor_].node_id)
                                          : std::nullopt;
    }
    if (report_view_)
    {
        const std::vector<runner::BuildReportEntry> rows =
            report_rows(*report_view_, report_sort_, report_measured_only_);
        return view_cursor_ < rows.size() ? std::optional(rows[view_cursor_].node_id)
                                          : std::nullopt;
    }
    return std::nullopt;
}

/// @brief Moves the cursor of the status or report table.
/// @param event Arrow, page, `Home`, or `End` key (and `j`, `k`, `g`, `G`).
/// @throws None.
void CommandsPage::move_view_cursor(const Event &event)
{
    const std::size_t count = view_row_count();
    const std::size_t last = count == 0 ? 0 : count - 1;
    const std::size_t page = std::max<std::size_t>(1, view_rows_ - 1);
    if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        view_cursor_ -= view_cursor_ > 0 ? 1 : 0;
    }
    else if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        view_cursor_ = std::min(view_cursor_ + 1, last);
    }
    else if (event == Event::PageUp)
    {
        view_cursor_ -= std::min(view_cursor_, page);
    }
    else if (event == Event::PageDown)
    {
        view_cursor_ = std::min(view_cursor_ + page, last);
    }
    else if (event == Event::Home || event == Event::Character('g'))
    {
        view_cursor_ = 0;
    }
    else if (event == Event::End || event == Event::Character('G'))
    {
        view_cursor_ = last;
    }
}

/// @brief Opens the selected package's log in `$PAGER`.
/// @throws None. A missing log is reported in the header.
void CommandsPage::open_selected_log()
{
    const std::optional<std::string> node = view_selected_node();
    if (!node)
    {
        return;
    }
    const std::filesystem::path path = runner::package_log_path(job_log_dir_, *node);
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
    {
        message_ = "No log for " + *node + " yet (" + path.string() + ").";
        return;
    }
    open_in_pager(path);
}

/// @brief Handles keys of the status and report views.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_view_key(const Event &event)
{
    if (!status_view_ && !report_view_)
    {
        return handle_scroll_key(event);
    }
    message_.clear();
    if (event == Event::Character('f'))
    {
        if (status_view_)
        {
            status_filter_ =
                status_filter_ == StatusFilter::Pending ? StatusFilter::All : StatusFilter::Pending;
        }
        else
        {
            report_measured_only_ = !report_measured_only_;
        }
        view_cursor_ = 0;
    }
    else if (event == Event::Character('o') && report_view_)
    {
        report_sort_ = next_report_sort(report_sort_);
        view_cursor_ = 0;
    }
    else if (event == Event::Return || event == Event::Character('l'))
    {
        open_selected_log();
    }
    else if (event == Event::Character('r') && !job_running())
    {
        start_job();
    }
    else if (event == Event::Character('s') && job_running())
    {
        job_->stop();
    }
    else
    {
        move_view_cursor(event);
    }
    return true;
}

/// @brief Runs `report` for the build the dashboard follows: its plan, rootfs, and logs.
/// @throws None. A missing `report` form leaves the dashboard open.
void CommandsPage::run_report_for_build()
{
    const std::optional<std::size_t> index = find_form("report");
    if (!index || job_running())
    {
        message_ = job_running() ? "A command is still running; press o to show it." : "";
        return;
    }
    const runner::BuildView &build = dashboard_->view();
    selected_command_ = *index;
    form_focused_ = true;
    const auto set = [this](const std::string &name, const std::string &value)
    {
        const std::optional<std::size_t> option = option_index(name);
        if (option && !value.empty())
        {
            static_cast<void>(form().set_value(*option, value));
        }
    };
    set("plan", command_option_value(build.argv, "plan", 'p').value_or(std::string{}));
    set("rootfs", build.rootfs);
    set("logs", build.log_dir);
    show_dashboard_ = false;
    start_job();
}

} // namespace alfs::tui
