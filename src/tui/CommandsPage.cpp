#include "CommandsPage.hpp"

#include "alfs/core/CommandCatalog.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::tui
{
using ftxui::Event;

namespace
{
/// @brief Descriptor on which the child writes its event stream.
constexpr int kEventsFd = 3;

/// @brief Finds the running `alfs-builder` executable.
/// @return Path of `/proc/self/exe`, or `alfs-builder` (looked up in `PATH`) when unreadable.
/// @throws None.
std::string current_program()
{
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::string("alfs-builder") : self.string();
}

/// @brief Tells whether a key switches the top tab or saves, so the page must pass it on.
/// @param event Key event.
/// @return True for 1-7, F1-F7, and F10.
/// @throws None.
bool is_global_key(const Event &event)
{
    for (const Event &key :
         {Event::F1, Event::F2, Event::F3, Event::F4, Event::F5, Event::F6, Event::F7, Event::F10})
    {
        if (event == key)
        {
            return true;
        }
    }
    return event.is_character() && event.character().size() == 1 && event.character()[0] >= '1' &&
           event.character()[0] <= '7';
}
} // namespace

CommandsPage::CommandsPage(const core::DistroConfig &config, std::string config_path,
                           std::string program, std::function<void()> request_redraw)
    : config_path_(std::move(config_path))
    , program_(program.empty() ? current_program() : std::move(program))
    , request_redraw_(std::move(request_redraw))
{
    for (const core::CommandSpec *spec : core::command_catalog())
    {
        forms_.emplace_back(*spec, config, config_path_);
    }
    const auto doctor = std::ranges::find_if(forms_, [](const CommandForm &entry)
                                             { return entry.spec().name == "doctor"; });
    selected_command_ =
        doctor == forms_.end() ? 0 : static_cast<std::size_t>(doctor - forms_.begin());
}

CommandsPage::~CommandsPage() = default;

bool CommandsPage::editing() const
{
    return editing_;
}

CommandForm &CommandsPage::form()
{
    return forms_.at(selected_command_);
}

const CommandForm &CommandsPage::form() const
{
    return forms_.at(selected_command_);
}

std::vector<FormRow> CommandsPage::rows() const
{
    return form().rows();
}

bool CommandsPage::job_running() const
{
    return job_ && !job_->status().finished();
}

bool CommandsPage::handle_event(const Event &event)
{
    if (event == Event::Custom || event.is_mouse())
    {
        return false;
    }
    if (editing_)
    {
        return handle_edit_key(event);
    }
    if (confirming_)
    {
        return handle_confirm_key(event);
    }
    if (is_global_key(event))
    {
        return false;
    }
    if (show_output_)
    {
        return handle_output_key(event);
    }
    return form_focused_ ? handle_form_key(event) : handle_list_key(event);
}

/// @brief Handles keys in the command list: move, open the form, run, show the last output.
/// @param event Key event.
/// @return True when consumed; Esc is left to the configurator.
/// @throws None.
bool CommandsPage::handle_list_key(const Event &event)
{
    if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        selected_command_ -= selected_command_ > 0 ? 1 : 0;
        form_row_ = 0;
        message_.clear();
        return true;
    }
    if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        selected_command_ = std::min(selected_command_ + 1, forms_.size() - 1);
        form_row_ = 0;
        message_.clear();
        return true;
    }
    if (event == Event::Return || event == Event::ArrowRight || event == Event::Tab)
    {
        form_focused_ = true;
        return true;
    }
    if (event == Event::Character('r'))
    {
        request_run();
        return true;
    }
    if (event == Event::Character('o') && job_)
    {
        show_output_ = true;
        return true;
    }
    return event != Event::Escape && event != Event::Backspace;
}

/// @brief Handles keys in the form: move between rows, change values, run.
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool CommandsPage::handle_form_key(const Event &event)
{
    const std::vector<FormRow> form_rows = rows();
    form_row_ = std::min(form_row_, form_rows.size() - 1);
    const FormRow &row = form_rows[form_row_];
    if (event == Event::Escape || event == Event::TabReverse || event == Event::Tab ||
        (event == Event::ArrowLeft && row.kind != FormRowKind::Option))
    {
        form_focused_ = false;
    }
    else if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        form_row_ -= form_row_ > 0 ? 1 : 0;
    }
    else if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        form_row_ = std::min(form_row_ + 1, form_rows.size() - 1);
    }
    else if (event == Event::Return || event == Event::Character(' '))
    {
        activate_row(row, 1);
    }
    else if (event == Event::ArrowLeft || event == Event::ArrowRight)
    {
        activate_row(row, event == Event::ArrowRight ? 1 : -1);
    }
    else if (event == Event::Delete && row.kind != FormRowKind::Run)
    {
        form().reset(row.option);
    }
    else if (event == Event::Character('d'))
    {
        form().reset_all();
    }
    else if (event == Event::Character('r'))
    {
        request_run();
    }
    else if (event == Event::Character('o') && job_)
    {
        show_output_ = true;
    }
    return true;
}

/// @brief Applies Enter, Space, Left, or Right to a form row.
/// @param row Focused row.
/// @param step +1 for Enter, Space, and Right; -1 for Left.
/// @throws None.
void CommandsPage::activate_row(const FormRow &row, int step)
{
    message_.clear();
    if (row.kind == FormRowKind::Run)
    {
        if (step > 0)
        {
            request_run();
        }
        return;
    }
    if (row.kind == FormRowKind::AdvancedToggle)
    {
        form().toggle_advanced();
        return;
    }
    if (row.kind == FormRowKind::ListChoice)
    {
        form().toggle_list_choice(row.option, row.choice);
        return;
    }
    switch (form().spec().options.at(row.option).type)
    {
    case core::OptionType::Flag:
        form().toggle_flag(row.option);
        break;
    case core::OptionType::Choice:
        form().cycle_choice(row.option, step);
        break;
    default:
        if (step > 0)
        {
            open_editor(row.option);
        }
        break;
    }
}

/// @brief Opens the one-line value dialog for an option.
/// @param option Option index.
/// @throws None.
void CommandsPage::open_editor(std::size_t option)
{
    editing_ = true;
    edit_option_ = option;
    edit_buffer_ = form().value(option);
    edit_cursor_ = edit_buffer_.size();
    edit_error_.clear();
}

/// @brief Handles keys of the value dialog: editing, Enter stores, Esc cancels.
/// @param event Key event.
/// @return Always true; the dialog takes every key.
/// @throws None.
bool CommandsPage::handle_edit_key(const Event &event)
{
    if (event == Event::Escape)
    {
        editing_ = false;
    }
    else if (event == Event::Return)
    {
        const std::optional<std::string> error = form().set_value(edit_option_, edit_buffer_);
        editing_ = error.has_value();
        edit_error_ = error.value_or("");
    }
    else if (event == Event::Backspace && edit_cursor_ > 0)
    {
        edit_buffer_.erase(--edit_cursor_, 1);
    }
    else if (event == Event::Delete && edit_cursor_ < edit_buffer_.size())
    {
        edit_buffer_.erase(edit_cursor_, 1);
    }
    else if (event == Event::ArrowLeft)
    {
        edit_cursor_ -= edit_cursor_ > 0 ? 1 : 0;
    }
    else if (event == Event::ArrowRight)
    {
        edit_cursor_ = std::min(edit_cursor_ + 1, edit_buffer_.size());
    }
    else if (event == Event::Home || event == Event::End)
    {
        edit_cursor_ = event == Event::Home ? 0 : edit_buffer_.size();
    }
    else if (event.is_character())
    {
        edit_buffer_.insert(edit_cursor_, event.character());
        edit_cursor_ += event.character().size();
    }
    return true;
}

/// @brief Handles the confirmation of a dangerous command: y runs, anything else cancels.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_confirm_key(const Event &event)
{
    confirming_ = false;
    if (event == Event::Character('y') || event == Event::Character('Y'))
    {
        start_job();
    }
    return true;
}

/// @brief Handles keys of the output panel: scrolling, Stop, rerun, and back to the form.
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool CommandsPage::handle_output_key(const Event &event)
{
    const long page = std::max(1, output_rows_ - 1);
    if (event == Event::Escape || event == Event::Backspace || event == Event::Character('q'))
    {
        show_output_ = false;
    }
    else if (event == Event::Character('s') || event == Event::Character('S'))
    {
        if (job_running())
        {
            job_->stop();
        }
    }
    else if (event == Event::Character('r') && !job_running())
    {
        start_job();
    }
    else if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        scroll_output(1);
    }
    else if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        scroll_output(-1);
    }
    else if (event == Event::PageUp || event == Event::PageDown)
    {
        scroll_output(event == Event::PageUp ? page : -page);
    }
    else if (event == Event::Home || event == Event::Character('g'))
    {
        scroll_output(static_cast<long>(job_ ? job_->lines().size() : 0));
    }
    else if (event == Event::End || event == Event::Character('G'))
    {
        output_scroll_ = 0;
    }
    return true;
}

/// @brief Scrolls the output panel; 0 lines from the end follows new output.
/// @param delta Lines towards older output (negative: towards newer output).
/// @throws None.
void CommandsPage::scroll_output(long delta)
{
    const long total = job_ ? static_cast<long>(job_->lines().size()) : 0;
    const long maximum = std::max(0L, total - output_rows_);
    const long scrolled = std::clamp(static_cast<long>(output_scroll_) + delta, 0L, maximum);
    output_scroll_ = static_cast<std::size_t>(scrolled);
}

/// @brief Checks the form and runs it, asking first when a dangerous option is set.
/// @throws None.
void CommandsPage::request_run()
{
    if (job_running())
    {
        message_ = "A command is still running; press o to show it.";
        return;
    }
    if (const std::optional<std::string> error = form().validation_error())
    {
        message_ = *error;
        return;
    }
    if (form().dangerous())
    {
        confirming_ = true;
        return;
    }
    start_job();
}

/// @brief Starts `alfs-builder --events fd:3 <command> ...` and opens the output panel.
/// @throws None. A start failure is shown in the output panel.
void CommandsPage::start_job()
{
    std::vector<std::string> argv = {program_, "--events", "fd:" + std::to_string(kEventsFd)};
    const std::vector<std::string> arguments = form().arguments();
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    runner::JobOptions options;
    options.argv = std::move(argv);
    options.events_fd = kEventsFd;
    options.on_update = [this]
    {
        if (!redraw_pending_.exchange(true) && request_redraw_)
        {
            request_redraw_();
        }
    };
    job_.reset(); // waits for (and terminates) the previous finished job
    job_ = std::make_unique<runner::JobRunner>(std::move(options));
    job_command_line_ = form().command_line("alfs-builder");
    show_output_ = true;
    output_scroll_ = 0;
    message_.clear();
    try
    {
        job_->start();
    }
    catch (const std::exception &error)
    {
        message_ = error.what();
    }
}

} // namespace alfs::tui
