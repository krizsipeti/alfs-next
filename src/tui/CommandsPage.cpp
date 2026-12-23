#include "CommandsPage.hpp"

#include "alfs/core/CommandCatalog.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/tui/CustomPackageInfo.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "BuildDashboard.hpp"

namespace alfs::tui
{
using ftxui::Event;

namespace
{
/// @brief Writes settings as TOML with the package selection sorted.
/// @param config Settings.
/// @return TOML text; the menu keeps the selection sorted, a hand-written file may not.
/// @throws None.
std::string comparable_toml(core::DistroConfig config)
{
    std::ranges::sort(config.selected_packages);
    return config.to_toml();
}

/// @brief Tells whether a `distro.toml` holds the given settings.
/// @param config Settings of the menu.
/// @param path Configuration file.
/// @return False when the file is missing, unreadable, or different; the order of the
///         selected packages does not count.
/// @throws None.
bool config_file_matches(const core::DistroConfig &config, const std::string &path)
{
    std::error_code error;
    if (path.empty() || !std::filesystem::exists(path, error))
    {
        return false;
    }
    try
    {
        return comparable_toml(core::DistroConfig::load_from_file(path)) == comparable_toml(config);
    }
    catch (const std::exception &)
    {
        return false;
    }
}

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
                           std::string program, CommandsHost host)
    : config_(config)
    , config_path_(std::move(config_path))
    , program_(program.empty() ? current_program() : std::move(program))
    , host_(std::move(host))
{
    for (const core::CommandSpec *spec : core::command_catalog())
    {
        forms_.emplace_back(*spec, config, config_path_);
    }
    apply_saved_defaults();
    const auto doctor = std::ranges::find_if(forms_, [](const CommandForm &entry)
                                             { return entry.spec().name == "doctor"; });
    selected_command_ =
        doctor == forms_.end() ? 0 : static_cast<std::size_t>(doctor - forms_.begin());
    dashboard_ = std::make_unique<BuildDashboard>("logs",
                                                  [this]
                                                  {
                                                      if (!redraw_pending_.exchange(true) &&
                                                          host_.request_redraw)
                                                      {
                                                          host_.request_redraw();
                                                      }
                                                  });
    dashboard_->attach();
    const runner::BuildRunState state = dashboard_->view().state;
    if (state == runner::BuildRunState::Running || state == runner::BuildRunState::Interrupted ||
        state == runner::BuildRunState::Stopped || state == runner::BuildRunState::Failed)
    {
        prompt_ = RunPrompt::AttachBuild;
    }
}

CommandsPage::~CommandsPage() = default;

bool CommandsPage::editing() const
{
    return editing_ || picking_ || log_prompting();
}

/// @brief Tells whether a log view's search prompt is open (dashboard or run history).
/// @return True while a search term is typed.
/// @throws None.
bool CommandsPage::log_prompting() const
{
    return (show_dashboard_ && dashboard_ && dashboard_->log_prompting()) ||
           (show_history_ && show_history_log_ && history_log_.prompting());
}

bool CommandsPage::offers_attach() const
{
    return prompt_ == RunPrompt::AttachBuild;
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
    if (event.is_mouse() && show_dashboard_)
    {
        return handle_dashboard_key(event);
    }
    if (event.is_mouse() && show_history_ && show_history_log_)
    {
        return handle_history_log_key(event);
    }
    if (event == Event::Custom || event.is_mouse())
    {
        return false;
    }
    if (editing_)
    {
        return handle_edit_key(event);
    }
    if (picking_)
    {
        return handle_picker_key(event);
    }
    if (prompt_ == RunPrompt::ApplyPreview)
    {
        return handle_apply_key(event);
    }
    if (prompt_ != RunPrompt::None)
    {
        return handle_confirm_key(event);
    }
    if (is_global_key(event) && !log_prompting())
    {
        return false;
    }
    if (show_dashboard_)
    {
        return handle_dashboard_key(event);
    }
    if (show_output_)
    {
        return handle_output_key(event);
    }
    if (show_history_)
    {
        return handle_history_key(event);
    }
    if (show_home_ && handle_home_key(event))
    {
        return true;
    }
    if (event == Event::Character('h'))
    {
        open_history();
        return true;
    }
    if (event == Event::Character('w'))
    {
        open_home();
        return true;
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
    if (event == Event::Character('o') && build_selected() &&
        dashboard_->view().state != runner::BuildRunState::None)
    {
        open_dashboard();
        return true;
    }
    if (event == Event::Character('o') && job_)
    {
        show_output_ = true;
        return true;
    }
    if (event == Event::Character('a'))
    {
        open_dashboard();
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
    else if (event == Event::Character('s'))
    {
        ask_save_defaults();
    }
    else if (event == Event::Character('r'))
    {
        request_run();
    }
    else if (event == Event::Character('o') && build_selected() &&
             dashboard_->view().state != runner::BuildRunState::None)
    {
        open_dashboard();
    }
    else if (event == Event::Character('o') && job_)
    {
        show_output_ = true;
    }
    else if (event == Event::Character('c') && build_selected())
    {
        doctor_ = DoctorResult{};
        doctor_job_.reset();
        preflight_.reset();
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
    if (!form().spec().options.at(option).picker.empty())
    {
        open_picker(option);
        return;
    }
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

/// @brief Handles an open question before a run.
///
/// @details For a dangerous command or a file it would replace, y runs (after the next question,
/// if any) and any other key cancels. For an
/// unsaved configuration, s saves and runs, r runs with the file as it is, and
/// any other key cancels.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_confirm_key(const Event &event)
{
    const RunPrompt prompt = std::exchange(prompt_, RunPrompt::None);
    const bool yes = event == Event::Character('y') || event == Event::Character('Y');
    if (prompt == RunPrompt::Dangerous && yes)
    {
        start_job();
    }
    else if (prompt == RunPrompt::BuildWarnings && yes)
    {
        begin_build(true);
    }
    else if (prompt == RunPrompt::AttachBuild && event == Event::Character('a'))
    {
        open_dashboard();
    }
    else if (prompt == RunPrompt::UnsavedConfig && event == Event::Character('s'))
    {
        save_and_run();
    }
    else if (prompt == RunPrompt::UnsavedConfig && event == Event::Character('r'))
    {
        confirm_and_start();
    }
    else if (prompt == RunPrompt::SaveDefaults && yes)
    {
        save_defaults();
    }
    else if (prompt == RunPrompt::Overwrite && yes)
    {
        if (form().dangerous())
        {
            prompt_ = RunPrompt::Dangerous;
            return true;
        }
        start_job();
    }
    return true;
}

/// @brief Starts the command after asking about a file it would replace or a dangerous option.
/// @throws None.
void CommandsPage::confirm_and_start()
{
    if (form().existing_output())
    {
        prompt_ = RunPrompt::Overwrite;
        return;
    }
    if (form().dangerous())
    {
        prompt_ = RunPrompt::Dangerous;
        return;
    }
    start_job();
}

/// @brief Saves the menu's settings to `distro.toml`, then runs the command.
/// @throws None. A save error is shown instead of running.
void CommandsPage::save_and_run()
{
    if (const std::optional<std::string> error =
            host_.save_config ? host_.save_config() : std::nullopt)
    {
        message_ = "Cannot save " + config_path_ + ": " + *error;
        return;
    }
    plan_freshness_.reset();
    confirm_and_start();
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
    else if (event == Event::Tab && has_result_view())
    {
        show_summary_ = !show_summary_;
    }
    else if (show_summary_)
    {
        return handle_view_key(event);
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

/// @brief Scrolls the summary view, which starts at the top.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_scroll_key(const Event &event)
{
    const std::size_t page = static_cast<std::size_t>(std::max(1, output_rows_ - 1));
    if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        summary_scroll_ -= summary_scroll_ > 0 ? 1 : 0;
    }
    else if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        ++summary_scroll_; // clamped when rendered
    }
    else if (event == Event::PageUp)
    {
        summary_scroll_ -= std::min(summary_scroll_, page);
    }
    else if (event == Event::PageDown)
    {
        summary_scroll_ += page;
    }
    else if (event == Event::Home || event == Event::Character('g'))
    {
        summary_scroll_ = 0;
    }
    else if (event == Event::Character('s') && job_running())
    {
        job_->stop();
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
    if (form().reads_config_file(config_path_))
    {
        if (const std::optional<std::string> error =
                host_.apply_edits ? host_.apply_edits() : std::nullopt)
        {
            message_ = *error;
            return;
        }
        for (CommandForm &entry : forms_)
        {
            entry.refresh_defaults(config_, config_path_);
        }
        if (!config_file_matches(config_, config_path_))
        {
            prompt_ = RunPrompt::UnsavedConfig;
            return;
        }
    }
    confirm_and_start();
}

void CommandsPage::poll()
{
    poll_build();
    if (job_handled_ || !job_ || !job_->status().finished())
    {
        return;
    }
    job_handled_ = true;
    finish_job();
}

/// @brief Reacts to a finished command: reloads the books after a successful `fetch`,
///        `custom-add`, or `custom-update` (command_changes_packages()), opens
///        the summary of a run (also a failed one) or the status or report view of a
///        successful run, and marks the plan freshness for
///        a new check.
/// @throws None.
void CommandsPage::finish_job()
{
    const bool succeeded = job_->status().succeeded();
    record_run();
    home_loaded_ = false;
    if (succeeded && command_changes_packages(job_command_) && host_.books_fetched)
    {
        host_.books_fetched();
    }
    plan_freshness_.reset();
    const bool has_view = succeeded && load_result_view();
    // A summary also explains a failure, such as the artifacts prefetch could not provide.
    if (has_view || job_->last_event("summary"))
    {
        show_summary_ = true;
        summary_scroll_ = 0;
    }
    if (succeeded && std::exchange(job_preview_, false))
    {
        prompt_ = RunPrompt::ApplyPreview;
    }
}

/// @brief Starts the selected command: `build` through its pre-flight, `add` and `remove` as a
///        `--dry-run` preview first, anything else directly.
/// @throws None. A start failure is shown in the output panel.
void CommandsPage::start_job()
{
    if (build_selected())
    {
        begin_build(false);
        return;
    }
    if (needs_preview())
    {
        launch_job({"--" + form().spec().preview_flag}, true);
        return;
    }
    launch_job({}, false);
}

/// @brief Starts `alfs-builder --events fd:3 <command> ...` and opens the output panel.
/// @param extra Arguments appended to the form's: the preview or confirmation flag.
/// @param preview Whether this run is the preview whose result asks to apply it.
/// @throws None. A start failure is shown in the output panel.
void CommandsPage::launch_job(const std::vector<std::string> &extra, bool preview)
{
    std::vector<std::string> argv = {program_, "--events", "fd:" + std::to_string(kEventsFd)};
    const std::vector<std::string> arguments = form().arguments();
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    argv.insert(argv.end(), extra.begin(), extra.end());
    note_job_start({argv.begin() + 3, argv.end()});
    runner::JobOptions options;
    options.argv = std::move(argv);
    options.events_fd = kEventsFd;
    options.on_update = [this]
    {
        if (!redraw_pending_.exchange(true) && host_.request_redraw)
        {
            host_.request_redraw();
        }
    };
    job_.reset(); // waits for (and terminates) the previous finished job
    job_ = std::make_unique<runner::JobRunner>(std::move(options));
    job_command_line_ = form().command_line("alfs-builder");
    for (const std::string &argument : extra)
    {
        job_command_line_ += " " + argument;
    }
    job_preview_ = preview;
    if (form().spec().name != job_command_)
    {
        view_cursor_ = 0; // a refresh of the same view keeps the selected row
        view_first_ = 0;
    }
    status_view_.reset();
    report_view_.reset();
    job_command_ = form().spec().name;
    const std::optional<std::size_t> logs = option_index("logs");
    job_log_dir_ = logs ? form().value(*logs) : std::string{};
    job_handled_ = false;
    show_output_ = true;
    show_summary_ = false;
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

/// @brief Checks the saved build plan against the inputs `plan` would read now.
/// @details The inputs are the menu's `distro.toml` (or the menu's settings when there is no
/// file), the book checkouts, and the rule files recorded in the plan.
/// @throws None.
void CommandsPage::refresh_plan_freshness()
{
    const auto plan = std::ranges::find_if(forms_, [](const CommandForm &entry)
                                           { return entry.spec().name == "plan"; });
    std::string directory{core::kDefaultPlanDirectory};
    if (plan != forms_.end())
    {
        const auto &options = plan->spec().options;
        const auto out = std::ranges::find_if(options, [](const core::OptionSpec &option)
                                              { return option.name == "out"; });
        if (out != options.end())
        {
            directory = plan->value(static_cast<std::size_t>(out - options.begin()));
        }
    }
    plan_freshness_ = check_plan_at(directory);
    plan_freshness_dir_ = directory;
}

/// @brief Reads the configuration a command run now would read.
/// @param error Receives a message when `distro.toml` exists but cannot be read.
/// @return The file's settings, or the built-in defaults when there is no (readable) file.
/// @throws None.
core::DistroConfig CommandsPage::file_config(std::string &error) const
{
    core::DistroConfig config;
    std::error_code exists_error;
    if (std::filesystem::exists(config_path_, exists_error))
    {
        try
        {
            config = core::DistroConfig::load_from_file(config_path_);
        }
        catch (const std::exception &failure)
        {
            error = config_path_ + " cannot be read: " + failure.what();
        }
    }
    return config;
}

/// @brief Checks a saved plan against `distro.toml`, the rule files, and the book checkouts.
/// @param directory Plan directory.
/// @return Freshness; an unreadable `distro.toml` is the first reason.
/// @throws None.
core::PlanFreshness CommandsPage::check_plan_at(const std::string &directory) const
{
    std::string config_error;
    const core::DistroConfig config = file_config(config_error);
    core::PlanFreshness freshness = core::check_plan_freshness(
        directory, config, parser::BookFetcher::current_revisions(config));
    if (!config_error.empty())
    {
        freshness.reasons.insert(freshness.reasons.begin(), config_error);
    }
    return freshness;
}

} // namespace alfs::tui
