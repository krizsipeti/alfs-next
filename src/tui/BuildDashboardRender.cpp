#include "alfs/runner/BuildProgress.hpp"
#include "alfs/runner/BuildReport.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include "BuildDashboard.hpp"
#include "ConfigMenuDetail.hpp"
#include "LogViewerView.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;
using runner::BuildRunState;
using runner::PackageRunStatus;

namespace
{
/// @brief Width of the package list column.
constexpr int kPackageColumnWidth = 50;
/// @brief Narrowest package list column, on small terminals.
constexpr int kMinPackageColumnWidth = 30;

/// @brief Width of the package list column for the terminal width.
/// @return 50 columns, or two fifths of a narrower terminal (at least 30).
/// @throws None.
int package_column_width()
{
    const int columns = Terminal::Size().dimx;
    return std::clamp((columns * 2) / 5, kMinPackageColumnWidth, kPackageColumnWidth);
}
/// @brief Rows of the header and the footer together.
constexpr int kChromeRows = 6;

/// @brief Current Unix time in milliseconds.
/// @return Milliseconds since the epoch.
/// @throws None.
std::int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// @brief Colours a package state.
/// @param status State.
/// @return Colour of the icon and the row.
/// @throws None.
Color status_color(PackageRunStatus status)
{
    switch (status)
    {
    case PackageRunStatus::Running:
        return Color::Yellow;
    case PackageRunStatus::Done:
        return Color::GreenLight;
    case PackageRunStatus::Failed:
        return Color::RedLight;
    case PackageRunStatus::Skipped:
        return kMcLightCyan;
    default:
        return Color::GrayDark;
    }
}

/// @brief Colours a build state.
/// @param state State.
/// @return Badge colour.
/// @throws None.
Color state_color(BuildRunState state)
{
    switch (state)
    {
    case BuildRunState::Running:
        return Color::Yellow;
    case BuildRunState::Succeeded:
        return Color::GreenLight;
    case BuildRunState::Stopped:
        return kMcLightCyan;
    default:
        return Color::RedLight;
    }
}

/// @brief Formats MiB as GB or MB.
/// @param megabytes Size in MiB.
/// @return `12.3 GB` or `850 MB`.
/// @throws None.
std::string size_text(double megabytes)
{
    std::ostringstream out;
    if (megabytes >= 1024.0)
    {
        out << std::fixed << std::setprecision(1) << megabytes / 1024.0 << " GB";
    }
    else
    {
        out << std::llround(megabytes) << " MB";
    }
    return out.str();
}

/// @brief Formats the right-hand column of a package row.
/// @param package Package.
/// @return Measured time (and SBU), or the estimate of a pending package.
/// @throws None.
std::string package_time(const runner::MonitoredPackage &package)
{
    if (package.seconds)
    {
        std::string text = runner::format_clock(*package.seconds);
        if (package.sbu)
        {
            std::ostringstream sbu;
            sbu << std::fixed << std::setprecision(1) << *package.sbu;
            text += " " + sbu.str() + "SBU";
        }
        return text;
    }
    if (package.status == PackageRunStatus::Pending || package.status == PackageRunStatus::Running)
    {
        std::ostringstream estimate;
        estimate << "~" << std::fixed << std::setprecision(1) << package.estimated_sbu << "SBU";
        return estimate.str();
    }
    return {};
}

/// @brief Formats the elapsed time, the resumed build's total, and the ETA of the header.
/// @param elapsed Seconds of this run.
/// @param earlier Seconds earlier runs measured for the packages this run skipped.
/// @param eta Formatted ETA.
/// @return `elapsed 0:49   total 2:51:02   ETA 4:02:51 `; no total without earlier time.
/// @throws None.
std::string timing_text(std::int64_t elapsed, std::int64_t earlier, const std::string &eta)
{
    std::string text = "elapsed " + runner::format_clock(elapsed) + "   ";
    if (earlier > 0)
    {
        text += "total " + runner::format_clock(elapsed + earlier) + "   ";
    }
    return text + "ETA " + eta + " ";
}

/// @brief Cuts text to a width, marking the cut.
/// @param text Text.
/// @param width Columns.
/// @return Text of at most @p width bytes.
/// @throws None.
std::string fit(const std::string &text, std::size_t width)
{
    if (text.size() <= width)
    {
        return text;
    }
    return width < 2 ? text.substr(0, width) : text.substr(0, width - 1) + "~";
}
} // namespace

Element BuildDashboard::render(int height)
{
    const int body = std::max(3, height - kChromeRows);
    Element columns =
        log_full_
            ? render_log(body) | reflect(log_box_) | flex
            : hbox({render_packages(body) | reflect(packages_box_) |
                        size(WIDTH, EQUAL, package_column_width()),
                    separator() | color(kMcBorder), render_log(body) | reflect(log_box_) | flex});
    return vbox({render_header(), separator() | color(kMcBorder),
                 std::move(columns) | size(HEIGHT, EQUAL, body), separator() | color(kMcBorder),
                 render_footer()});
}

/// @brief Renders the progress line and the current package.
/// @return Two header rows.
/// @throws None.
Element BuildDashboard::render_header() const
{
    const runner::BuildView &build = view();
    const bool active = build.state == BuildRunState::Running;
    const std::int64_t end_ms = active ? now_ms() : build.last_event_ms;
    const std::int64_t elapsed = std::max<std::int64_t>(0, (end_ms - build.started_ms) / 1000);
    std::string eta = "--";
    if (active && build.eta_seconds)
    {
        const std::int64_t since = std::max<std::int64_t>(0, (now_ms() - build.progress_ms) / 1000);
        eta = runner::format_clock(std::max<std::int64_t>(0, *build.eta_seconds - since));
    }
    // Progress counts every finished node; once the build ended, only the built ones count.
    const std::size_t done =
        active ? build.done
               : static_cast<std::size_t>(std::ranges::count_if(
                     build.packages,
                     [](const runner::MonitoredPackage &package)
                     {
                         return package.status == runner::PackageRunStatus::Done ||
                                package.status == runner::PackageRunStatus::Skipped;
                     }));
    const float fraction =
        build.total == 0 ? 0.0F : static_cast<float>(done) / static_cast<float>(build.total);
    const Element first = hbox(
        {text(" BUILD ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
         text(" " + runner::build_state_name(build.state) + " ") | color(state_color(build.state)) |
             bold,
         text(build.dry_run ? "(dry run) " : "") | dim,
         text(std::to_string(done) + "/" + std::to_string(build.total) + " packages "),
         gauge(fraction) | color(Color::GreenLight) | bgcolor(kMcInput) | size(WIDTH, EQUAL, 30),
         text(" " + std::to_string(std::lround(fraction * 100.0F)) + "%"), filler(),
         text(timing_text(elapsed, runner::earlier_build_seconds(build), eta)) | bold});
    std::string now;
    if (active && !build.current_node.empty())
    {
        now = "▶ " + build.current_node + (build.step.empty() ? "" : "  ·  " + build.step);
    }
    else if (build.state == BuildRunState::Failed)
    {
        now = "✗ " + runner::describe_build_failure(build);
        if (!build.failed_error.empty())
        {
            now += ": " + build.failed_error;
        }
    }
    else if (build.state == BuildRunState::Stopped)
    {
        now = build.stop_reason == "interrupted"
                  ? "■ stopped at " + build.stop_node + " (interrupted, it builds again on resume)"
                  : "■ stopped before " + build.stop_node + " (" + build.stop_reason + ")";
    }
    else if (build.state == BuildRunState::Interrupted)
    {
        now = "✗ the build process is gone without finishing (killed or crashed)";
    }
    else if (build.state == BuildRunState::Succeeded)
    {
        now = "✓ every package is built";
    }
    else if (active)
    {
        now = "preparing (host requirements, bootstrap)...";
    }
    return vbox({first, text(" " + now) | color(state_color(build.state))});
}

/// @brief Renders the package list around the focused package.
/// @param rows Rows available.
/// @return Package list column.
/// @throws None.
Element BuildDashboard::render_packages(int rows) const
{
    const std::vector<runner::MonitoredPackage> &packages = view().packages;
    if (packages.empty())
    {
        return text(" Waiting for the build plan...") | dim;
    }
    const auto shown = static_cast<std::size_t>(rows);
    const std::size_t focused = focused_package();
    std::size_t first = focused > (shown / 2) ? focused - (shown / 2) : 0;
    first = std::min(first, packages.size() > shown ? packages.size() - shown : 0);
    Elements lines;
    for (std::size_t index = first; index < packages.size() && lines.size() < shown; ++index)
    {
        const runner::MonitoredPackage &package = packages[index];
        const std::string time = package_time(package);
        const std::size_t room = static_cast<std::size_t>(package_column_width()) - 4 - time.size();
        Element row = hbox({text(" "),
                            text(runner::package_status_icon(package.status)) |
                                color(status_color(package.status)),
                            text(" " + fit(package.id, room)), filler(), text(time + " ") | dim});
        if (package.status == PackageRunStatus::Pending)
        {
            row = row | dim;
        }
        if (index == focused)
        {
            row = cursor_ ? row | inverted : row | bold;
        }
        lines.push_back(row);
    }
    return vbox(std::move(lines));
}

/// @brief Renders the log pane over the focused package's log.
///
/// @details The pane switches to another log when the focused package changes,
/// except while it has the keyboard and is scrolled away from the end, so a log
/// being read does not jump to the next package.
///
/// @param rows Rows available.
/// @return Log column.
/// @throws None.
Element BuildDashboard::render_log(int rows)
{
    if (!log_focused_ || log_viewer_.following() || log_viewer_.path().empty())
    {
        log_viewer_.open(log_to_show());
    }
    return render_log_viewer(log_viewer_, rows, log_viewer_.path().filename().string(),
                             log_focused_);
}

/// @brief Renders peak memory, rootfs size, and the message or the next steps.
/// @return Two footer rows.
/// @throws None.
Element BuildDashboard::render_footer() const
{
    const runner::BuildView &build = view();
    std::string stats = "Peak memory ";
    stats += build.peak_rss_kb > 0
                 ? runner::format_memory_kb(build.peak_rss_kb) + " (" + build.peak_node + ")"
                 : "--";
    stats += "   Rootfs ";
    stats += build.rootfs_mb ? size_text(*build.rootfs_mb) : "--";
    stats += " of ~" + size_text(build.estimated_disk_mb) + " estimated   Events " +
             (log_dir_ / runner::kBuildEventsFile).string();
    Element next = text(" " + message_) | color(Color::Yellow);
    if (message_.empty() && build.state == BuildRunState::Failed && !build.failed_node.empty())
    {
        next = text(" ✗ " + runner::describe_build_failure(build) +
                    ".  t Retry this package   Enter Read the log   r Resume the build") |
               color(Color::RedLight) | bold;
    }
    else if (message_.empty() && build.state == BuildRunState::Failed)
    {
        next = text(" ✗ " + runner::describe_build_failure(build) + ".  Enter Read the output") |
               color(Color::RedLight) | bold;
    }
    else if (message_.empty() && build.state != BuildRunState::Running &&
             build.state != BuildRunState::Succeeded && build.state != BuildRunState::None)
    {
        next = text(" r Resume continues where the build stopped.") | color(kMcLightCyan);
    }
    else if (message_.empty() && stop_after_requested_ && build.state == BuildRunState::Running)
    {
        next = text(" Stops after the current package.") | color(Color::Yellow);
    }
    return vbox({text(" " + stats) | dim, next});
}

} // namespace alfs::tui
