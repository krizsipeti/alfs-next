// The run history of the Commands tab: recording finished runs, listing them, and running
// one again through its form.

#include "alfs/runner/JobRunner.hpp"
#include "alfs/tui/RunHistory.hpp"
#include "alfs/tui/SummaryView.hpp"

#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"
#include "LogViewerView.hpp"

using ftxui::Element;
using ftxui::Elements;
using ftxui::Event;

namespace alfs::tui
{

namespace
{
/// @brief Rows the history list moves on PageUp and PageDown.
constexpr std::size_t kHistoryPage = 10;

/// @brief Returns the current Unix time.
/// @return Milliseconds since the epoch.
/// @throws None.
std::int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace

/// @brief Remembers when and with which arguments the job that starts now runs.
/// @param arguments Arguments after `alfs-builder`, subcommand first.
/// @throws None.
void CommandsPage::note_job_start(std::vector<std::string> arguments)
{
    job_started_ms_ = now_ms();
    job_arguments_ = std::move(arguments);
}

/// @brief Adds the finished job to the run history with its output and summary.
/// @throws None. A history that cannot be written is reported in `message_`.
void CommandsPage::record_run()
{
    const runner::JobStatus status = job_->status();
    RunRecord record;
    record.command = job_command_;
    record.arguments = job_arguments_;
    record.command_line = job_command_line_;
    record.started_ms = job_started_ms_;
    record.finished_ms = now_ms();
    record.exit_code = status.exit_code;
    record.status = runner::describe_job_status(status);
    record.preview = job_preview_;
    if (const std::optional<nlohmann::json> summary = job_->last_event("summary"))
    {
        record.summary = *summary;
    }
    std::vector<std::string> lines;
    for (const runner::OutputLine &line : job_->lines())
    {
        lines.push_back(line.text);
    }
    try
    {
        const std::filesystem::path directory = run_history_directory(config_path_);
        record.log = write_run_log(directory, record, lines);
        append_run_record(directory, record);
    }
    catch (const std::exception &error)
    {
        message_ = "Cannot write the run history: " + std::string(error.what());
    }
}

/// @brief Shows the run history in place of the form.
/// @throws None.
void CommandsPage::open_history()
{
    history_ = load_run_history(run_history_directory(config_path_));
    history_cursor_ = 0;
    history_first_ = 0;
    show_history_ = true;
    message_.clear();
}

/// @brief Loads a recorded run into its command's form.
/// @param run Whether to run it right away (through the usual questions and previews).
/// @throws None. An unknown command or argument is shown in `message_`.
void CommandsPage::load_history_entry(bool run)
{
    if (history_.empty())
    {
        return;
    }
    const RunRecord &record = history_.at(history_cursor_);
    const std::optional<std::size_t> index = find_form(record.command);
    if (!index)
    {
        message_ = record.command + " is no longer in the menu";
        return;
    }
    selected_command_ = *index;
    std::vector<std::string> arguments = record.arguments;
    if (!arguments.empty() && arguments.front() == record.command)
    {
        arguments.erase(arguments.begin());
    }
    if (const std::optional<std::string> error = form().load_arguments(arguments))
    {
        message_ = "Cannot load the run: " + *error;
        return;
    }
    show_history_ = false;
    form_focused_ = true;
    form_row_ = 0;
    if (run)
    {
        request_run();
    }
}

/// @brief Handles keys of the run history.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_history_key(const Event &event)
{
    if (show_history_log_)
    {
        return handle_history_log_key(event);
    }
    const std::size_t count = history_.size();
    if (event == Event::Escape || event == Event::Character('h') || event == Event::Backspace)
    {
        show_history_ = false;
    }
    else if ((event == Event::ArrowUp || event == Event::Character('k')) && history_cursor_ > 0)
    {
        --history_cursor_;
    }
    else if ((event == Event::ArrowDown || event == Event::Character('j')) &&
             history_cursor_ + 1 < count)
    {
        ++history_cursor_;
    }
    else if (event == Event::PageUp)
    {
        history_cursor_ -= std::min(history_cursor_, kHistoryPage);
    }
    else if (event == Event::PageDown && count > 0)
    {
        history_cursor_ = std::min(history_cursor_ + kHistoryPage, count - 1);
    }
    else if (event == Event::Return || event == Event::Character('e'))
    {
        load_history_entry(false);
    }
    else if (event == Event::Character('r'))
    {
        load_history_entry(true);
    }
    else if (event == Event::Character('l') && count > 0 &&
             !history_.at(history_cursor_).log.empty())
    {
        open_in_pager(run_history_directory(config_path_) / history_.at(history_cursor_).log);
    }
    else if (event == Event::Character('v') && count > 0 &&
             !history_.at(history_cursor_).log.empty())
    {
        history_log_.open(run_history_directory(config_path_) / history_.at(history_cursor_).log);
        history_log_.home();
        show_history_log_ = true;
    }
    return true;
}

/// @brief Handles keys of the full-page log of a recorded run.
/// @param event Key or mouse event.
/// @return True when used (every key except a mouse click).
/// @throws None.
bool CommandsPage::handle_history_log_key(const Event &event)
{
    if (handle_log_viewer_event(history_log_, event))
    {
        return true;
    }
    if (event.is_mouse())
    {
        return false;
    }
    if (event == Event::Escape || event == Event::Backspace || event == Event::Character('q'))
    {
        show_history_log_ = false;
    }
    else if (event == Event::Character('l'))
    {
        open_in_pager(history_log_.path());
    }
    return true;
}

/// @brief Renders one run of the history list.
/// @param record Run.
/// @param selected Whether the row has the cursor.
/// @return Row: start time, command, status, duration.
/// @throws None.
Element CommandsPage::render_history_row(const RunRecord &record, bool selected)
{
    using namespace ftxui;
    const bool ok = record.exit_code == 0;
    const Element row =
        hbox({text(" " + format_run_time(record.started_ms) + "  "),
              text(record.command + (record.preview ? " (preview)" : "")) | size(WIDTH, EQUAL, 20),
              text(record.status) | size(WIDTH, EQUAL, 22) |
                  color(ok ? Color::GreenLight : Color::RedLight),
              text(format_run_duration(record.finished_ms - record.started_ms)) | dim});
    return selected ? row | bgcolor(detail::kMcCyan) | color(Color::Black) : row;
}

/// @brief Renders the run history: the list and the details of the selected run.
/// @return History column.
/// @throws None.
Element CommandsPage::render_history() const
{
    using namespace ftxui;
    Elements lines = {
        hbox({text(" Run history") | bold | color(detail::kMcLightCyan),
              text("  " + std::to_string(history_.size()) + " runs, newest first; kept in " +
                   run_history_directory(config_path_).string()) |
                  dim})};
    if (history_.empty())
    {
        lines.push_back(text(" No command has run from this menu yet.") | dim);
        lines.push_back(filler());
        return vbox(std::move(lines));
    }
    Elements rows;
    for (std::size_t index = 0; index < history_.size(); ++index)
    {
        rows.push_back(render_history_row(history_[index], index == history_cursor_));
    }
    lines.push_back(scroll_window(std::move(rows), history_cursor_, history_box_, history_first_));
    lines.push_back(separator() | color(detail::kMcBorder));
    const RunRecord &record = history_.at(history_cursor_);
    lines.push_back(paragraph(" $ " + record.command_line) | bold);
    lines.push_back(text(" " + format_run_time(record.started_ms) + " to " +
                         format_run_time(record.finished_ms) + ", " + record.status +
                         (record.log.empty() ? "" : ", log: " + record.log)) |
                    dim);
    if (record.summary.is_object())
    {
        const std::vector<std::string> summary = summary_lines(record.summary);
        for (std::size_t index = 0; index < summary.size() && index < 6; ++index)
        {
            lines.push_back(text(" " + summary[index]));
        }
    }
    return vbox(std::move(lines));
}

} // namespace alfs::tui
