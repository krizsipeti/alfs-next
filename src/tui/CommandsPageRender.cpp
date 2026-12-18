#include "alfs/core/JsonValues.hpp"
#include "alfs/tui/ScrollWindow.hpp"
#include "alfs/tui/SummaryView.hpp"
#include "alfs/tui/Workflow.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstddef>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "BuildDashboard.hpp"
#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"
#include "LogViewerView.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Width of the command list column.
constexpr int kCommandListWidth = 18;
/// @brief Narrowest option-name column of the form.
constexpr int kMinOptionNameWidth = 16;
/// @brief Rows the output panel uses around the output lines.
constexpr int kOutputChromeRows = 5;
/// @brief Colour of changed values.
const Color kChangedColor = Color::Yellow;
/// @brief Colour of standard-error lines.
const Color kStderrColor = Color::RGB(255, 150, 150);

/// @brief Formats the left column of a form row.
/// @param option Option description.
/// @return `--name` or `-c --name`, padded by the caller.
/// @throws None.
std::string option_label(const core::OptionSpec &option)
{
    return option.positional ? "<" + option.name + ">" : "--" + option.name;
}

/// @brief Returns the width of the option-name column: the longest label of the spec plus a gap.
/// @param spec Command description.
/// @return Column width, at least `kMinOptionNameWidth`.
/// @throws None.
int option_name_width(const core::CommandSpec &spec)
{
    std::size_t widest = 0;
    for (const core::OptionSpec &option : spec.options)
    {
        widest = std::max(widest, option_label(option).size());
    }
    return std::max(kMinOptionNameWidth, static_cast<int>(widest) + 2);
}

/// @brief Colours a job status text.
/// @param status Job status.
/// @return Colour: yellow while running, green for success, red otherwise.
/// @throws None.
Color status_color(const runner::JobStatus &status)
{
    if (!status.finished())
    {
        return Color::Yellow;
    }
    return status.succeeded() ? Color::GreenLight : Color::RedLight;
}

/// @brief Describes the last `progress` event of a running job.
/// @param job Job.
/// @return ` 12/40 name`, or empty when the job finished or wrote no progress.
/// @throws None.
std::string progress_text(const runner::JobRunner &job)
{
    const std::optional<nlohmann::json> event =
        job.status().finished() ? std::nullopt : job.last_event("progress");
    if (!event || core::json_int64(*event, "total") == 0)
    {
        return {};
    }
    const std::string node = core::json_string(*event, "node_id");
    return " " + std::to_string(core::json_int64(*event, "done")) + "/" +
           std::to_string(core::json_int64(*event, "total")) + (node.empty() ? "" : " " + node);
}

/// @brief Counts the final status of every step reported by `step` events.
/// @param events Events of the job.
/// @return `11 ok, 1 warning, 0 failed`, or empty when no step was reported.
/// @throws None.
std::string summarize_steps(const std::vector<nlohmann::json> &events)
{
    std::map<std::string, std::string> statuses;
    for (const nlohmann::json &event : events)
    {
        if (core::json_string(event, "event") == "step")
        {
            statuses[core::json_string(event, "id")] = core::json_string(event, "status");
        }
    }
    if (statuses.empty())
    {
        return {};
    }
    std::map<std::string, int> counts;
    for (const auto &[id, status] : statuses)
    {
        ++counts[status];
    }
    return "Steps: " + std::to_string(counts["ok"]) + " ok, " + std::to_string(counts["warning"]) +
           " warnings, " + std::to_string(counts["failed"]) + " failed";
}

/// @brief Formats a number with one decimal.
/// @param value Number.
/// @return `12.5`.
/// @throws None.
std::string one_decimal(double value)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << value;
    return out.str();
}

/// @brief Colours a plan freshness state.
/// @param state State.
/// @return Green for fresh, yellow for stale or unknown, red for unreadable, dim grey otherwise.
/// @throws None.
Color plan_state_color(core::PlanState state)
{
    switch (state)
    {
    case core::PlanState::Fresh:
        return Color::GreenLight;
    case core::PlanState::Stale:
    case core::PlanState::Untracked:
        return Color::Yellow;
    case core::PlanState::Unreadable:
        return Color::RedLight;
    default:
        return Color::GrayLight;
    }
}

/// @brief Renders one captured output line.
/// @param line Output line.
/// @return Coloured row.
/// @throws None.
Element render_output_line(const runner::OutputLine &line)
{
    Element row = text(line.text.empty() ? " " : line.text);
    switch (line.stream)
    {
    case runner::OutputStream::Stderr:
        return row | color(kStderrColor);
    case runner::OutputStream::Notice:
        return row | color(kMcLightCyan) | dim;
    default:
        return row;
    }
}
} // namespace

Element CommandsPage::render(int height)
{
    redraw_pending_ = false;
    if (!plan_freshness_ && !job_running())
    {
        refresh_plan_freshness();
    }
    if (show_home_ && !home_loaded_)
    {
        refresh_home();
    }
    if (build_selected() && !show_dashboard_ && !preflight_ && !show_home_)
    {
        refresh_preflight();
    }
    Element base;
    if (show_dashboard_)
    {
        base = dashboard_->render(height);
    }
    else if (show_output_)
    {
        base = render_output(height);
    }
    else if (show_history_ && show_history_log_)
    {
        base =
            render_log_viewer(history_log_, height, history_log_.path().filename().string(), true);
    }
    else
    {
        Element panel = render_form();
        if (show_history_)
        {
            panel = render_history();
        }
        else if (show_home_)
        {
            panel = render_home();
        }
        base = hbox({render_command_list(), separator() | color(kMcBorder), panel | flex});
    }
    if (editing_)
    {
        return render_edit_dialog(std::move(base));
    }
    if (picking_)
    {
        return render_picker(std::move(base));
    }
    if (prompt_ == RunPrompt::ApplyPreview)
    {
        return vbox({std::move(base) | flex, render_apply_bar()});
    }
    if (prompt_ != RunPrompt::None)
    {
        return render_confirm_dialog(std::move(base));
    }
    return base;
}

/// @brief Renders the list of commands on the left.
/// @return Command list column.
/// @throws None.
Element CommandsPage::render_command_list() const
{
    Elements entries = {text(" COMMANDS") | bold | color(kMcLightCyan), text("")};
    for (std::size_t index = 0; index < forms_.size(); ++index)
    {
        const bool selected = index == selected_command_;
        const std::string &name = forms_[index].spec().name;
        Element entry = text((selected ? " > " : "   ") + name);
        if (name == "plan" && plan_freshness_)
        {
            const core::PlanState state = plan_freshness_->state;
            entry =
                hbox({entry, filler(),
                      text(core::plan_state_name(state) + " ") | color(plan_state_color(state))});
        }
        if (selected && !form_focused_)
        {
            entry = entry | bgcolor(kMcCyan) | color(Color::Black) | bold;
        }
        else if (selected)
        {
            entry = entry | bold;
        }
        entries.push_back(entry);
    }
    entries.push_back(filler());
    if (job_)
    {
        const runner::JobStatus status = job_->status();
        entries.push_back(text(" Last run:") | dim);
        entries.push_back(paragraph(" " + runner::describe_job_status(status)) |
                          color(status_color(status)));
    }
    return vbox(std::move(entries)) | size(WIDTH, EQUAL, kCommandListWidth);
}

/// @brief Renders the form of the selected command with its command-line preview.
/// @return Form column.
/// @throws None.
Element CommandsPage::render_form() const
{
    const std::vector<FormRow> form_rows = rows();
    const std::size_t focused = std::min(form_row_, form_rows.size() - 1);
    // The plan state, the pre-flight, and the rows scroll together; the focused row (or the first
    // one while the command list has the focus) stays in view, and the help line stays below.
    Elements body = form().spec().name == "plan" ? render_plan_state() : Elements{};
    if (build_selected())
    {
        const Elements preflight = render_preflight();
        body.insert(body.end(), preflight.begin(), preflight.end());
    }
    const std::size_t first_row = body.size();
    for (std::size_t index = 0; index < form_rows.size(); ++index)
    {
        body.push_back(render_form_row(form_rows[index], form_focused_ && index == focused));
    }
    std::string help;
    const FormRow &row = form_rows[focused];
    if (row.kind == FormRowKind::Option || row.kind == FormRowKind::ListChoice)
    {
        const core::OptionSpec &option = form().spec().options.at(row.option);
        help = option_label(option) + ": " + option.help;
    }
    Elements lines = {hbox({text(" " + form().spec().name) | bold | color(kMcLightCyan),
                            text("  " + form().spec().summary) | dim}),
                      scroll_window(std::move(body), form_focused_ ? first_row + focused : 0,
                                    form_box_, form_first_),
                      separator() | color(kMcBorder),
                      // A fixed height keeps the measured window height valid when the help wraps.
                      hbox({text(" "), paragraph(help) | flex}) | dim | size(HEIGHT, EQUAL, 2),
                      separator() | color(kMcBorder)};
    lines.push_back(text(" Command line") | color(kMcLightCyan));
    lines.push_back(paragraph(" $ " + form().command_line("alfs-builder")) | bold);
    if (!message_.empty())
    {
        lines.push_back(text(" " + message_) | color(Color::RedLight) | bold);
    }
    return vbox(std::move(lines));
}

/// @brief Shows the lines of the form that fit, scrolled so that the focused line is visible.
///
/// @details The height is the one measured at the previous frame (`reflect`).
/// The window moves only as far as needed, so the top lines (the pre-flight)
/// stay in view while the cursor is near them. Hidden lines are counted in a
/// `▲ n more` line at the top and a `▼ n more` line at the bottom.
///
/// @param lines One element per line.
/// @param focus_line Line that must be visible.
/// @param box Receives the window's box at this render; its height sizes the next one.
/// @param first_line First line shown; updated.
/// @return Window element that fills the remaining height.
/// @throws None.
Element CommandsPage::scroll_window(Elements lines, std::size_t focus_line, Box &box,
                                    std::size_t &first_line)
{
    const int measured = box.y_max - box.y_min + 1;
    const std::size_t height =
        static_cast<std::size_t>(std::max(3, measured > 1 ? measured : Terminal::Size().dimy - 16));
    const std::size_t total = lines.size();
    const std::size_t first = scroll_window_first(first_line, total, height, focus_line);
    first_line = first;
    const std::size_t shown = scroll_window_rows(first, total, height);
    Elements window;
    if (first > 0)
    {
        window.push_back(text(" ▲ " + std::to_string(first) + " more") | dim);
    }
    for (std::size_t index = first; index < first + shown && index < total; ++index)
    {
        window.push_back(std::move(lines[index]));
    }
    if (first + shown < total)
    {
        window.push_back(text(" ▼ " + std::to_string(total - first - shown) + " more") | dim);
    }
    window.push_back(filler());
    return vbox(std::move(window)) | flex | reflect(box);
}

/// @brief Renders the freshness of the saved build plan above the plan form.
/// @return State, reasons, and totals of the plan.
/// @throws None.
Elements CommandsPage::render_plan_state() const
{
    if (!plan_freshness_)
    {
        return {};
    }
    const core::PlanFreshness &plan = *plan_freshness_;
    Elements lines = {hbox(
        {text(" Saved plan in " + plan_freshness_dir_ + ": ") | dim,
         text(core::plan_state_name(plan.state)) | bold | color(plan_state_color(plan.state))})};
    if (plan.state == core::PlanState::Fresh || plan.state == core::PlanState::Stale ||
        plan.state == core::PlanState::Untracked)
    {
        lines.push_back(text(" " + std::to_string(plan.node_count) + " build steps, " +
                             one_decimal(plan.estimated_sbu) + " SBU, " +
                             one_decimal(plan.estimated_disk_mb / 1024.0) + " GB disk, " +
                             std::to_string(plan.warnings.size()) + " warnings") |
                        dim);
    }
    for (const std::string &reason : plan.reasons)
    {
        lines.push_back(text("   - " + reason) | color(Color::Yellow));
    }
    lines.push_back(text(""));
    return lines;
}

/// @brief Renders one row of the form.
/// @param row Row to render.
/// @param focused Whether the row has the cursor.
/// @return Row element.
/// @throws None.
Element CommandsPage::render_form_row(const FormRow &row, bool focused) const
{
    Element element;
    if (row.kind == FormRowKind::Run)
    {
        element = hbox({text("  "), text(" Run [r] ") | bgcolor(focused ? kMcCyan : kMcInput) |
                                        color(focused ? Color::Black : Color::White) | bold});
        return focused ? element | focus : element;
    }
    if (row.kind == FormRowKind::AdvancedToggle)
    {
        element = text(std::string(form().advanced_shown() ? "  v " : "  > ") +
                       "Advanced options (" + std::to_string(form().advanced_count()) + ")") |
                  color(kMcLightCyan);
    }
    else
    {
        const core::OptionSpec &option = form().spec().options.at(row.option);
        const bool first = row.kind == FormRowKind::Option || row.choice == 0;
        const std::string marker = form().changed(row.option) && first ? " * " : "   ";
        element = hbox(
            {text(marker) | color(kChangedColor),
             text(first ? option_label(option) : "") |
                 size(WIDTH, EQUAL, option_name_width(form().spec())),
             row.kind == FormRowKind::ListChoice
                 ? text(std::string(form().list_choice_selected(row.option, row.choice) ? "[x] "
                                                                                        : "[ ] ") +
                        option.choices.at(row.choice))
                 : render_option_value(row.option)});
        if (!form().applies(row.option))
        {
            std::string needs;
            for (const std::string &name : option.needs)
            {
                needs += (needs.empty() ? "" : ", ") + ("--" + name);
            }
            element = hbox({element | dim, text("  (needs " + needs + ")") | dim});
        }
    }
    if (focused)
    {
        element = element | bgcolor(kMcCyan) | color(Color::Black) | focus;
    }
    return element;
}

/// @brief Renders the value of an Option row, highlighted when changed.
/// @param option Option index.
/// @return Value element with a "from distro.toml" note for configured defaults.
/// @throws None.
Element CommandsPage::render_option_value(std::size_t option) const
{
    const core::OptionSpec &spec = form().spec().options.at(option);
    const std::string &value = form().value(option);
    std::string shown;
    switch (spec.type)
    {
    case core::OptionType::Flag:
        shown = value == "true" ? "[x]" : "[ ]";
        break;
    case core::OptionType::Choice:
        shown = "< " + (value.empty() ? std::string("choose") : value) + " >";
        break;
    default:
        shown = value.empty() ? "(not set)" : value;
        break;
    }
    Element element = text(shown);
    if (form().changed(option))
    {
        element = element | color(kChangedColor) | bold;
    }
    Element note = emptyElement();
    if (form().default_saved(option) && !form().changed(option))
    {
        note = text("  (saved default)") | dim;
    }
    else if (form().default_from_config(option) && !form().changed(option))
    {
        note = text("  (from distro.toml)") | dim;
    }
    return hbox({element, note});
}

/// @brief Renders the output panel of the last run.
/// @param height Rows available for the page.
/// @return Output panel.
/// @throws None.
Element CommandsPage::render_output(int height)
{
    // The command line wraps when it is wider than the panel.
    const int width = std::max(20, Terminal::Size().dimx - 2);
    const auto command_rows =
        static_cast<int>(wrap_text_rows(" $ " + job_command_line_, width).size());
    const int rows = std::max(3, height - kOutputChromeRows - std::max(0, command_rows - 1));
    output_rows_ = rows; // paging uses the last rendered height
    if (show_summary_ && has_result_view())
    {
        return vbox({render_output_header(), separator() | color(kMcBorder),
                     render_result_view(rows), separator() | color(kMcBorder),
                     render_result_footer()});
    }
    const std::vector<runner::OutputLine> lines =
        job_ ? job_->lines() : std::vector<runner::OutputLine>{};
    const std::string live = job_ ? job_->live_line() : std::string{};
    const std::size_t end = lines.size() - std::min(output_scroll_, lines.size());
    const std::size_t begin = end - std::min<std::size_t>(end, static_cast<std::size_t>(rows));
    Elements visible;
    for (std::size_t index = begin; index < end; ++index)
    {
        visible.push_back(render_output_line(lines[index]));
    }
    if (!live.empty() && output_scroll_ == 0)
    {
        // A progress line redrawn with carriage returns (git clone --progress).
        if (visible.size() >= static_cast<std::size_t>(rows))
        {
            visible.erase(visible.begin());
        }
        visible.push_back(text(live) | dim);
    }
    std::string position = std::to_string(lines.size()) + " lines";
    if (output_scroll_ > 0)
    {
        position += ", scrolled up " + std::to_string(output_scroll_) + " (End follows)";
    }
    std::string step =
        job_ ? summarize_steps(job_->events()) + progress_text(*job_) : std::string{};
    if (const std::optional<nlohmann::json> event =
            job_ && !job_->status().finished() ? job_->last_event("step") : std::nullopt)
    {
        step += " | last: " + event->value("label", std::string{}) + " - " +
                event->value("status", std::string{});
    }
    return vbox({render_output_header(), separator() | color(kMcBorder),
                 vbox(std::move(visible)) | size(HEIGHT, EQUAL, rows),
                 separator() | color(kMcBorder),
                 hbox({text(" " + step), filler(), text(position + " ") | dim})});
}

/// @brief Builds the rows of the summary view from the job's `summary` event.
/// @return Title, `label: value` rows, and the numbered warnings, unwrapped.
/// @throws None.
std::vector<std::string> CommandsPage::summary_rows() const
{
    const std::optional<nlohmann::json> event = job_ ? job_->last_event("summary") : std::nullopt;
    return event ? summary_lines(*event) : std::vector<std::string>{};
}

/// @brief Renders the scrollable summary view.
/// @param rows Rows available.
/// @return Summary rows from `summary_scroll_`; long warnings wrap.
/// @throws None.
Element CommandsPage::render_summary(int rows)
{
    const std::vector<std::string> wrapped =
        wrap_summary_lines(summary_rows(), std::max(20, Terminal::Size().dimx - 2));
    const auto shown = static_cast<std::size_t>(rows);
    summary_scroll_ = clamp_scroll(summary_scroll_, wrapped.size(), shown);
    summary_position_ = scroll_position(summary_scroll_, shown, wrapped.size());
    Elements visible;
    for (std::size_t index = summary_scroll_; index < wrapped.size() && visible.size() < shown;
         ++index)
    {
        const Element row = text(" " + wrapped[index]);
        visible.push_back(index == 0 ? row | bold | color(kMcLightCyan) : row);
    }
    return vbox(std::move(visible)) | size(HEIGHT, EQUAL, rows);
}

/// @brief Renders the title, status, and command line of the output panel.
/// @return Header rows.
/// @throws None.
Element CommandsPage::render_output_header() const
{
    const runner::JobStatus status = job_ ? job_->status() : runner::JobStatus{};
    const std::string status_text =
        message_.empty() ? runner::describe_job_status(status) : message_;
    return vbox(
        {hbox({text(" OUTPUT ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
               text("  " + status_text + " ") | color(status_color(status)) | bold, filler(),
               text(job_ && job_->pid() > 0 ? "pid " + std::to_string(job_->pid()) + " " : "") |
                   dim}),
         paragraph(" $ " + job_command_line_) | bold});
}

/// @brief Overlays the one-line value dialog.
/// @param base Page underneath.
/// @return Page with the dialog.
/// @throws None.
Element CommandsPage::render_edit_dialog(Element base) const
{
    const core::OptionSpec &option = form().spec().options.at(edit_option_);
    const std::string before = edit_buffer_.substr(0, edit_cursor_);
    const std::string at = edit_cursor_ < edit_buffer_.size() ? edit_buffer_.substr(edit_cursor_, 1)
                                                              : std::string(" ");
    const std::string after =
        edit_cursor_ < edit_buffer_.size() ? edit_buffer_.substr(edit_cursor_ + 1) : "";
    const Element input = hbox({text(before), text(at) | inverted, text(after), filler()}) |
                          bgcolor(kMcInput) | size(WIDTH, GREATER_THAN, 40);
    const Element dialog =
        vbox(
            {text(" " + option_label(option) + " ") | bold | bgcolor(kMcCyan) | color(Color::Black),
             text(" " + option.help) | dim, input,
             edit_error_.empty() ? emptyElement()
                                 : text(" " + edit_error_) | color(Color::RedLight),
             text(" Enter store   Esc cancel") | dim}) |
        kMcFrame | bgcolor(kMcBlue);
    return dbox({std::move(base), dialog | clear_under | center});
}

/// @brief Overlays the confirmation of a dangerous command.
/// @param base Page underneath.
/// @return Page with the dialog.
/// @throws None.
/// @brief Describes the unfinished build the attach question is about.
/// @return Its state, progress, process, and events file.
/// @throws None.
std::string CommandsPage::attach_build_text() const
{
    const runner::BuildView &build = dashboard_->view();
    const std::size_t built = built_package_count(build);
    return " " + runner::build_state_name(build.state) + ": " + std::to_string(built) + " of " +
           std::to_string(build.total) + " packages built" +
           (build.pid > 0 ? " (pid " + std::to_string(build.pid) + ")" : "") +
           ". Its events are in logs/" + runner::kBuildEventsFile + ".";
}

Element CommandsPage::render_confirm_dialog(Element base) const
{
    std::string title = " RUN A COMMAND THAT CHANGES DATA? ";
    std::string body = " $ " + form().command_line("alfs-builder");
    std::string keys = " y run   any other key cancels";
    Color title_color = Color::Red;
    if (prompt_ == RunPrompt::UnsavedConfig)
    {
        title = " SAVE THE SETTINGS FIRST? ";
        body = " " + form().spec().name + " reads " + config_path_ +
               ". It differs from the settings in this menu.";
        keys = " s save and run   r run with the file as it is   Esc cancel";
        title_color = kMcCyan;
    }
    else if (prompt_ == RunPrompt::SaveDefaults)
    {
        title = " SAVE AS DEFAULT? ";
        body = describe_default_changes();
        keys = " y save   any other key cancels";
        title_color = kMcCyan;
    }
    else if (prompt_ == RunPrompt::Overwrite)
    {
        title = " REPLACE THE EXISTING FILE? ";
        body = " " + form().existing_output().value_or(std::string{}) + " exists. " +
               form().spec().name + " overwrites it.";
        keys = " y overwrite   any other key cancels";
        title_color = Color::Yellow;
    }
    else if (prompt_ == RunPrompt::BuildWarnings)
    {
        title = " START THE BUILD DESPITE WARNINGS? ";
        const std::size_t warnings = preflight_ ? warning_count(*preflight_) : 0;
        body = " The pre-flight found " + std::to_string(warnings) +
               (warnings == 1 ? " warning" : " warnings") +
               " (or is still checking). They do not stop the build; read them first.";
        keys = " y start anyway   any other key cancels";
        title_color = Color::Yellow;
    }
    else if (prompt_ == RunPrompt::AttachBuild)
    {
        title =
            " A BUILD IS " + std::string(dashboard_->view().state == runner::BuildRunState::Running
                                             ? "RUNNING "
                                             : "NOT FINISHED ");
        body = attach_build_text();
        keys = " a attach (show the dashboard)   any other key closes";
        title_color = kMcCyan;
    }
    const Element dialog = vbox({text(title) | bold | bgcolor(title_color) | color(Color::Black),
                                 paragraph(body), text(keys) | dim}) |
                           kMcFrame | bgcolor(kMcBlue) | size(WIDTH, LESS_THAN, 70);
    return dbox({std::move(base), dialog | clear_under | center});
}

/// @brief Renders the pre-flight checks above the `build` form.
/// @return One line per check and per fix, then a blank line; none before the first check.
/// @throws None.
Elements CommandsPage::render_preflight() const
{
    if (!preflight_)
    {
        return {};
    }
    Elements lines = {text(" Pre-flight") | color(kMcLightCyan) | bold};
    for (const PreflightCheck &check : *preflight_)
    {
        std::string icon = "✓";
        Color tone = Color::GreenLight;
        if (check.level == CheckLevel::Pending)
        {
            icon = "…";
            tone = Color::GrayLight;
        }
        else if (check.level == CheckLevel::Warning)
        {
            icon = "!";
            tone = Color::Yellow;
        }
        else if (check.level == CheckLevel::Blocking)
        {
            icon = "✗";
            tone = Color::RedLight;
        }
        lines.push_back(
            hbox({text("  " + icon + " ") | color(tone) | bold,
                  text(check.label) | size(WIDTH, EQUAL, 12), text(check.detail) | color(tone)}));
        if (!check.fix.empty())
        {
            lines.push_back(text("      " + check.fix) | dim);
        }
    }
    lines.push_back(text(""));
    return lines;
}

/// @brief Overlays the picker of plan nodes (`--break-at`) or installed packages.
/// @param base Page underneath.
/// @return Page with the picker.
/// @throws None.
/// @brief Number of package rows the picker shows (and moves on PageUp and PageDown).
/// @details The dialog takes the terminal's height less its border, title, filter, count, and
/// key lines and a margin of three rows above and below.
/// @return At least three rows.
/// @throws None.
std::size_t CommandsPage::picker_rows()
{
    return static_cast<std::size_t>(std::max(3, ftxui::Terminal::Size().dimy - 12));
}

Element CommandsPage::render_picker(Element base) const
{
    const std::size_t visible_rows = picker_rows();
    const std::vector<PlanNodeChoice> matches = picker_matches();
    const std::size_t cursor = matches.empty() ? 0 : std::min(picker_cursor_, matches.size() - 1);
    const std::size_t first = cursor >= visible_rows ? cursor - visible_rows + 1 : 0;
    // The node ID column grows with the terminal: a third of it, 40 to 60 columns.
    const int id_width = std::clamp(ftxui::Terminal::Size().dimx / 3, 40, 60);
    Elements rows;
    for (std::size_t index = first; index < matches.size() && rows.size() < visible_rows; ++index)
    {
        const Element row = hbox({text(" " + matches[index].id) | size(WIDTH, EQUAL, id_width),
                                  text(matches[index].name) | dim});
        rows.push_back(index == cursor ? row | bgcolor(kMcCyan) | color(Color::Black) : row);
    }
    if (rows.empty())
    {
        rows.push_back(text(" No package matches.") | dim);
    }
    const Element dialog =
        vbox({text(picker_title()) | bold | bgcolor(kMcCyan) | color(Color::Black),
              hbox({text(" Filter: "), text(picker_query_ + " ") | bgcolor(kMcInput)}),
              text(" " + std::to_string(matches.size()) + " of " +
                   std::to_string(picker_nodes_.size()) + " packages") |
                  dim,
              vbox(std::move(rows)),
              text(" Enter pick   Del clear   type to filter   Esc cancel") | dim}) |
        kMcFrame | bgcolor(kMcBlue) | size(WIDTH, GREATER_THAN, 70);
    return dbox({std::move(base), dialog | clear_under | center});
}

std::vector<std::pair<std::string, std::string>> CommandsPage::key_hints() const
{
    if (editing_)
    {
        return {{"Enter", "Store"}, {"Esc", "Cancel"}};
    }
    if (picking_)
    {
        return {{"Enter", "Pick"}, {"Del", "Clear"}, {"Esc", "Cancel"}};
    }
    if (prompt_ == RunPrompt::ApplyPreview)
    {
        return {{"y", "Apply"}, {"Up/Down", "Browse"}, {"Tab", "Output"}, {"Esc", "Cancel"}};
    }
    if (prompt_ == RunPrompt::AttachBuild)
    {
        return {{"a", "Attach"}, {"Esc", "Close"}};
    }
    if (show_dashboard_)
    {
        return dashboard_->key_hints();
    }
    if (prompt_ == RunPrompt::UnsavedConfig)
    {
        return {{"s", "Save and run"}, {"r", "Run as saved"}, {"Esc", "Cancel"}};
    }
    if (show_home_ && !show_history_ && !show_output_ && !show_dashboard_)
    {
        return {{"Up/Down", "Step"}, {"Enter", "Open form"}, {"r", "Run"},
                {"f/c/p/b", "Jump"}, {"h", "History"},       {"Esc", "Commands"}};
    }
    if (show_history_ && show_history_log_)
    {
        std::vector<std::pair<std::string, std::string>> hints = log_viewer_key_hints(history_log_);
        if (!history_log_.prompting())
        {
            hints.insert(hints.end(), {{"l", "$PAGER"}, {"Esc", "History"}});
        }
        return hints;
    }
    if (show_history_)
    {
        return {{"Up/Down", "Select"}, {"Enter", "Load"}, {"r", "Run again"},
                {"v", "View log"},     {"l", "$PAGER"},   {"Esc", "Back"}};
    }
    if (show_output_ && show_summary_)
    {
        return result_key_hints();
    }
    if (show_output_)
    {
        std::vector<std::pair<std::string, std::string>> hints = {
            {"s", "Stop"},     {"Up/Down", "Scroll"}, {"PgUp/PgDn", "Page"},
            {"End", "Follow"}, {"r", "Run again"},    {"Esc", "Back to form"}};
        if (has_result_view())
        {
            hints.insert(hints.begin() + 1, {"Tab", result_view_name()});
        }
        return hints;
    }
    return form_key_hints();
}

/// @brief Lists the keys of the command list and the form.
/// @return Key and action pairs.
/// @throws None.
std::vector<std::pair<std::string, std::string>> CommandsPage::form_key_hints() const
{
    if (form_focused_ && build_selected())
    {
        return {{"Up/Down", "Move"},  {"Enter/Space", "Change"}, {"Del", "Default"}, {"r", "Start"},
                {"c", "Check again"}, {"o", "Dashboard"},        {"Esc", "Commands"}};
    }
    if (form_focused_)
    {
        return {{"Up/Down", "Move"}, {"Enter/Space", "Change"}, {"Left/Right", "Choice"},
                {"Del", "Default"},  {"d", "All defaults"},     {"s", "Save as default"},
                {"r", "Run"},        {"h", "History"},          {"Esc", "Commands"}};
    }
    return {{"Up/Down", "Command"},   {"Enter", "Form"},         {"r", "Run"},
            {"o", "Output"},          {"h", "History"},          {"w", "Workflow"},
            {"a", "Build dashboard"}, {"1-6", "Books/Settings"}, {"Esc", "Back"}};
}

} // namespace alfs::tui
