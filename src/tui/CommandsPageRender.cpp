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

#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Width of the command list column.
constexpr int kCommandListWidth = 18;
/// @brief Width of the option-name column of the form.
constexpr int kOptionNameWidth = 16;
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

/// @brief Counts the final status of every step reported by `step` events.
/// @param events Events of the job.
/// @return `11 ok, 1 warning, 0 failed`, or empty when no step was reported.
/// @throws None.
std::string summarize_steps(const std::vector<nlohmann::json> &events)
{
    std::map<std::string, std::string> statuses;
    for (const nlohmann::json &event : events)
    {
        if (event.value("event", std::string{}) == "step")
        {
            statuses[event.value("id", std::string{})] = event.value("status", std::string{});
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
    Element base =
        show_output_
            ? render_output(height)
            : hbox({render_command_list(), separator() | color(kMcBorder), render_form() | flex});
    if (editing_)
    {
        return render_edit_dialog(std::move(base));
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
    Elements lines = {hbox({text(" " + form().spec().name) | bold | color(kMcLightCyan),
                            text("  " + form().spec().summary) | dim}),
                      form().spec().name == "plan" ? render_plan_state() : text("")};
    for (std::size_t index = 0; index < form_rows.size(); ++index)
    {
        lines.push_back(render_form_row(form_rows[index], form_focused_ && index == focused));
    }
    std::string help;
    const FormRow &row = form_rows[focused];
    if (row.kind == FormRowKind::Option || row.kind == FormRowKind::ListChoice)
    {
        help = form().spec().options.at(row.option).help;
    }
    lines.push_back(text(""));
    lines.push_back(text(" " + help) | dim);
    lines.push_back(filler());
    lines.push_back(separator() | color(kMcBorder));
    lines.push_back(text(" Command line") | color(kMcLightCyan));
    lines.push_back(paragraph(" $ " + form().command_line("alfs-builder")) | bold);
    if (!message_.empty())
    {
        lines.push_back(text(" " + message_) | color(Color::RedLight) | bold);
    }
    return vbox(std::move(lines));
}

/// @brief Renders the freshness of the saved build plan above the plan form.
/// @return State, reasons, and totals of the plan.
/// @throws None.
Element CommandsPage::render_plan_state() const
{
    if (!plan_freshness_)
    {
        return text("");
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
    return vbox(std::move(lines));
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
             text(first ? option_label(option) : "") | size(WIDTH, EQUAL, kOptionNameWidth),
             row.kind == FormRowKind::ListChoice
                 ? text(std::string(form().list_choice_selected(row.option, row.choice) ? "[x] "
                                                                                        : "[ ] ") +
                        option.choices.at(row.choice))
                 : render_option_value(row.option)});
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
    const Element note = form().default_from_config(option) && !form().changed(option)
                             ? text("  (from distro.toml)") | dim
                             : emptyElement();
    return hbox({element, note});
}

/// @brief Renders the output panel of the last run.
/// @param height Rows available for the page.
/// @return Output panel.
/// @throws None.
Element CommandsPage::render_output(int height)
{
    const int rows = std::max(3, height - kOutputChromeRows);
    output_rows_ = rows; // paging uses the last rendered height
    if (show_summary_ && job_ && job_->last_event("summary"))
    {
        return vbox({render_output_header(), separator() | color(kMcBorder), render_summary(rows),
                     separator() | color(kMcBorder),
                     hbox({text(" Summary of the run") | color(kMcLightCyan), filler(),
                           text("Tab shows the output ") | dim})});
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
    std::string step = job_ ? summarize_steps(job_->events()) : std::string{};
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
    if (!event)
    {
        return {};
    }
    std::vector<std::string> result = {event->value("title", std::string{"Summary"}), ""};
    for (const nlohmann::json &item : event->value("items", nlohmann::json::array()))
    {
        if (item.is_object())
        {
            result.push_back("  " + item.value("label", std::string{}) + ": " +
                             item.value("value", std::string{}));
        }
    }
    const nlohmann::json warnings = event->value("warnings", nlohmann::json::array());
    result.emplace_back("");
    result.push_back("Warnings (" + std::to_string(warnings.size()) + ")");
    std::size_t number = 0;
    for (const nlohmann::json &warning : warnings)
    {
        if (warning.is_string())
        {
            result.push_back("  " + std::to_string(++number) + ". " + warning.get<std::string>());
        }
    }
    return result;
}

/// @brief Renders the scrollable summary view.
/// @param rows Rows available.
/// @return Summary rows from `summary_scroll_`; long warnings wrap.
/// @throws None.
Element CommandsPage::render_summary(int rows)
{
    std::vector<std::string> wrapped;
    const int width = std::max(20, Terminal::Size().dimx - 2);
    for (const std::string &row : summary_rows())
    {
        for (std::string &part : wrap_text_rows(row, width))
        {
            wrapped.push_back(std::move(part));
        }
    }
    const auto shown = static_cast<std::size_t>(rows);
    const std::size_t maximum = wrapped.size() > shown ? wrapped.size() - shown : 0;
    summary_scroll_ = std::min(summary_scroll_, maximum);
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
Element CommandsPage::render_confirm_dialog(Element base) const
{
    const bool unsaved = prompt_ == RunPrompt::UnsavedConfig;
    const Element title =
        unsaved ? text(" SAVE THE SETTINGS FIRST? ") | bold | bgcolor(kMcCyan) | color(Color::Black)
                : text(" RUN A COMMAND THAT CHANGES DATA? ") | bold | bgcolor(Color::Red) |
                      color(Color::White);
    const Element body = unsaved ? paragraph(" " + form().spec().name + " reads " + config_path_ +
                                             ". It differs from the settings in this menu.")
                                 : paragraph(" $ " + form().command_line("alfs-builder"));
    const std::string keys = unsaved ? " s save and run   r run with the file as it is   Esc cancel"
                                     : " y run   any other key cancels";
    const Element dialog = vbox({title, body, text(keys) | dim}) | kMcFrame | bgcolor(kMcBlue) |
                           size(WIDTH, LESS_THAN, 70);
    return dbox({std::move(base), dialog | clear_under | center});
}

std::vector<std::pair<std::string, std::string>> CommandsPage::key_hints() const
{
    if (editing_)
    {
        return {{"Enter", "Store"}, {"Esc", "Cancel"}};
    }
    if (prompt_ == RunPrompt::UnsavedConfig)
    {
        return {{"s", "Save and run"}, {"r", "Run as saved"}, {"Esc", "Cancel"}};
    }
    if (show_output_ && show_summary_)
    {
        return {{"Up/Down", "Scroll"},
                {"PgUp/PgDn", "Page"},
                {"Tab", "Output"},
                {"Esc", "Back to form"}};
    }
    if (show_output_)
    {
        std::vector<std::pair<std::string, std::string>> hints = {
            {"s", "Stop"},     {"Up/Down", "Scroll"}, {"PgUp/PgDn", "Page"},
            {"End", "Follow"}, {"r", "Run again"},    {"Esc", "Back to form"}};
        if (job_ && job_->last_event("summary"))
        {
            hints.insert(hints.begin() + 1, {"Tab", "Summary"});
        }
        return hints;
    }
    if (form_focused_)
    {
        return {{"Up/Down", "Move"}, {"Enter/Space", "Change"}, {"Left/Right", "Choice"},
                {"Del", "Default"},  {"d", "All defaults"},     {"r", "Run"},
                {"o", "Output"},     {"Esc", "Commands"}};
    }
    return {{"Up/Down", "Command"}, {"Enter", "Form"},         {"r", "Run"},
            {"o", "Output"},        {"1-6", "Books/Settings"}, {"Esc", "Back"}};
}

} // namespace alfs::tui
