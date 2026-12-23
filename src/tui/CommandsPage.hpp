#pragma once
// Internal to src/tui: the Commands tab of the configurator.
#include "alfs/core/Config.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/JobRunner.hpp"
#include "alfs/tui/BuildPreflight.hpp"
#include "alfs/tui/CommandForm.hpp"
#include "alfs/tui/LogViewer.hpp"
#include "alfs/tui/ReportViews.hpp"
#include "alfs/tui/RunHistory.hpp"
#include "alfs/tui/SavedDefaults.hpp"
#include "alfs/tui/Workflow.hpp"

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace alfs::tui
{

/// @brief What the Commands tab needs from the configurator around it.
struct CommandsHost
{
    /// @brief Thread-safe callback that redraws the screen.
    std::function<void()> request_redraw;
    /// @brief Copies the menu's edits into the configuration; returns an error or nothing.
    std::function<std::optional<std::string>()> apply_edits;
    /// @brief Writes the configuration to the menu's `distro.toml`; returns an error or nothing.
    std::function<std::optional<std::string>()> save_config;
    /// @brief Reloads the book data the menu shows after `fetch` changed the checkouts, or
    ///        `custom-add`/`custom-update` the custom packages.
    std::function<void()> books_fetched;
    /// @brief Runs a function with the terminal given back (for `$PAGER`).
    std::function<void(const std::function<void()> &)> with_terminal;
    /// @brief Saves option values as `distro.toml` settings (`config_key`, value) through the
    ///        settings page and writes the file; returns an error or nothing.
    std::function<std::optional<std::string>(
        const std::vector<std::pair<std::string, std::string>> &)>
        save_defaults;
};

class BuildDashboard;

/// @brief Which question the page asks before running.
enum class RunPrompt : std::uint8_t
{
    /// @brief No question is open.
    None,
    /// @brief The command changes data (an option marked dangerous is set).
    Dangerous,
    /// @brief The command would replace an existing output file (`CommandForm::existing_output`).
    Overwrite,
    /// @brief The command reads `distro.toml`, which differs from the menu's settings.
    UnsavedConfig,
    /// @brief `build` has pre-flight warnings; starting needs a confirmation.
    BuildWarnings,
    /// @brief The menu found a running or interrupted build at startup.
    AttachBuild,
    /// @brief A `--dry-run` preview of `add` or `remove` finished; y runs the command itself.
    ApplyPreview,
    /// @brief "Save as default" lists what it writes; y writes it.
    SaveDefaults
};

/// @brief The Commands tab: a form per `alfs-builder` subcommand and the output of the run.
///
/// @details The forms are generated from `core::command_catalog()`. Run starts
/// `alfs-builder --events fd:3 <command> ...` as a child process through
/// `runner::JobRunner`; the page never runs a command in-process. The output
/// panel shows the live output, the status, and the `step` events, a command's
/// `summary` event (totals and a scrollable warning list), the `build_status`
/// and `build_report` events of `status` and `report` as tables (filter, sort,
/// open a package log; CommandsPageReport.cpp), and Stop sends
/// `SIGINT` (then `SIGTERM`). A command that reads the menu's `distro.toml`
/// offers to save the menu's settings first. The page also shows whether the
/// build plan is fresh (`core::check_plan_freshness`). Destroying the page
/// terminates a running command. Keys are routed here by
/// `ConfigMenu::Session::handle_event`, which calls `poll` for every event.
class CommandsPage
{
public:
    /// @brief Creates the forms with defaults from the configuration.
    /// @param config Configuration of the menu; must outlive the page. Its saved edits give the
    ///        defaults.
    /// @param config_path Path of the loaded `distro.toml`, passed to commands that read it.
    /// @param program `alfs-builder` executable; empty uses `/proc/self/exe`.
    /// @param host Callbacks into the configurator.
    /// @throws None.
    CommandsPage(const core::DistroConfig &config, std::string config_path, std::string program,
                 CommandsHost host);

    CommandsPage(const CommandsPage &) = delete;
    CommandsPage &operator=(const CommandsPage &) = delete;
    CommandsPage(CommandsPage &&) = delete;
    CommandsPage &operator=(CommandsPage &&) = delete;

    /// @brief Terminates a running command.
    /// @throws None.
    ~CommandsPage();

    /// @brief Renders the command list and the form, or the output panel.
    /// @param height Rows available for the page.
    /// @return Page element.
    /// @throws None.
    ftxui::Element render(int height);

    /// @brief Handles a key while the Commands tab is shown.
    /// @param event Key event.
    /// @return True when consumed; tab keys, F10, and Esc in the command list are not.
    /// @throws None.
    bool handle_event(const ftxui::Event &event);

    /// @brief Handles a finished command on the UI thread: reloads books after `fetch`,
    ///        opens the summary, and marks the plan freshness for a new check.
    /// @throws None.
    void poll();

    /// @brief Tells whether a build was running or interrupted when the menu started.
    /// @return True while the attach question is open.
    /// @throws None.
    [[nodiscard]] bool offers_attach() const;

    /// @brief Tells whether a text field takes the keys, so digits and letters must be typed.
    /// @return True while editing a value, picking, or typing a log search.
    /// @throws None.
    [[nodiscard]] bool editing() const;

    /// @brief Returns the key hints of the current view.
    /// @return Key and description pairs.
    /// @throws None.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> key_hints() const;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> form_key_hints() const;
    [[nodiscard]] std::string attach_build_text() const;

private:
    ftxui::Element render_command_list() const;
    ftxui::Element render_form() const;
    ftxui::Element render_form_row(const FormRow &row, bool focused) const;
    ftxui::Element render_option_value(std::size_t option) const;
    ftxui::Element render_output(int height);
    ftxui::Element render_output_header() const;
    ftxui::Element render_edit_dialog(ftxui::Element base) const;
    ftxui::Element render_confirm_dialog(ftxui::Element base) const;
    [[nodiscard]] ftxui::Elements render_plan_state() const;
    [[nodiscard]] static ftxui::Element scroll_window(ftxui::Elements lines, std::size_t focus_line,
                                                      ftxui::Box &box, std::size_t &first);
    // Save as default (CommandsPageDefaults.cpp).
    void ask_save_defaults();
    void save_defaults();
    void apply_saved_defaults();
    [[nodiscard]] std::string describe_default_changes() const;
    // Workflow view (CommandsPageHome.cpp).
    void open_home();
    void refresh_home();
    [[nodiscard]] WorkflowInputs workflow_inputs() const;
    void open_step(const std::string &command, bool run);
    bool handle_home_key(const ftxui::Event &event);
    [[nodiscard]] ftxui::Element render_home() const;
    // Run history (CommandsPageHistory.cpp).
    void note_job_start(std::vector<std::string> arguments);
    void record_run();
    void open_history();
    void load_history_entry(bool run);
    bool handle_history_key(const ftxui::Event &event);
    bool handle_history_log_key(const ftxui::Event &event);
    [[nodiscard]] bool log_prompting() const;
    [[nodiscard]] ftxui::Element render_history() const;
    [[nodiscard]] static ftxui::Element render_history_row(const RunRecord &record, bool selected);
    ftxui::Element render_summary(int rows);
    [[nodiscard]] std::vector<std::string> summary_rows() const;
    void refresh_plan_freshness();
    [[nodiscard]] core::DistroConfig file_config(std::string &error) const;
    [[nodiscard]] core::PlanFreshness check_plan_at(const std::string &directory) const;
    // Build: pre-flight, dashboard, and the --break-at picker (CommandsPageBuild.cpp).
    void begin_build(bool warnings_confirmed);
    void start_build(const std::vector<std::string> &arguments);
    void open_dashboard();
    bool handle_dashboard_key(const ftxui::Event &event);
    void resume_build();
    void open_in_pager(const std::filesystem::path &path) const;
    void refresh_preflight();
    [[nodiscard]] PreflightInputs gather_preflight() const;
    void start_doctor_check(std::vector<std::string> arguments);
    void collect_doctor_result();
    void poll_build();
    void open_picker(std::size_t option);
    // Installed-package picker and preview runs (CommandsPagePackages.cpp).
    [[nodiscard]] std::vector<PlanNodeChoice> picker_choices(std::size_t option);
    void pick_node(const std::string &node_id);
    [[nodiscard]] bool needs_preview() const;
    [[nodiscard]] std::vector<std::string> confirmed_arguments() const;
    bool handle_apply_key(const ftxui::Event &event);
    [[nodiscard]] ftxui::Element render_apply_bar() const;
    [[nodiscard]] std::string picker_title() const;
    bool handle_picker_key(const ftxui::Event &event);
    [[nodiscard]] std::vector<PlanNodeChoice> picker_matches() const;
    [[nodiscard]] static std::size_t picker_rows();
    [[nodiscard]] std::optional<std::size_t> find_form(const std::string &name) const;
    [[nodiscard]] std::optional<std::size_t> option_index(const std::string &name) const;
    [[nodiscard]] bool build_selected() const;
    [[nodiscard]] ftxui::Elements render_preflight() const;
    ftxui::Element render_picker(ftxui::Element base) const;
    // Status and report views (CommandsPageReport.cpp).
    bool load_result_view();
    [[nodiscard]] bool has_result_view() const;
    [[nodiscard]] std::string result_view_name() const;
    ftxui::Element render_result_view(int rows);
    ftxui::Element render_status_view(int rows);
    ftxui::Element render_report_view(int rows);
    ftxui::Element render_view_rows(ftxui::Elements rows, int height);
    [[nodiscard]] ftxui::Element render_result_footer() const;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> result_key_hints() const;
    bool handle_view_key(const ftxui::Event &event);
    void move_view_cursor(const ftxui::Event &event);
    [[nodiscard]] std::size_t view_row_count() const;
    [[nodiscard]] std::optional<std::string> view_selected_node() const;
    void open_selected_log();
    void run_report_for_build();
    bool handle_list_key(const ftxui::Event &event);
    bool handle_form_key(const ftxui::Event &event);
    bool handle_output_key(const ftxui::Event &event);
    bool handle_edit_key(const ftxui::Event &event);
    bool handle_confirm_key(const ftxui::Event &event);
    bool handle_scroll_key(const ftxui::Event &event);
    void activate_row(const FormRow &row, int step);
    void open_editor(std::size_t option);
    void request_run();
    void start_job();
    void launch_job(const std::vector<std::string> &extra, bool preview);
    void save_and_run();
    void confirm_and_start();
    void finish_job();
    [[nodiscard]] bool job_running() const;
    [[nodiscard]] CommandForm &form();
    [[nodiscard]] const CommandForm &form() const;
    [[nodiscard]] std::vector<FormRow> rows() const;
    void scroll_output(long delta);

    const core::DistroConfig &config_;
    std::string config_path_;
    std::string program_;
    CommandsHost host_;
    std::atomic<bool> redraw_pending_{false};
    std::vector<CommandForm> forms_;
    std::size_t selected_command_ = 0;
    bool form_focused_ = false;
    std::size_t form_row_ = 0;
    /// @brief Box of the form's scrolling window at the last render, for its height.
    mutable ftxui::Box form_box_;
    /// @brief First line of the form's scrolling window.
    mutable std::size_t form_first_ = 0;
    std::string message_;

    // Value dialog.
    bool editing_ = false;
    std::size_t edit_option_ = 0;
    std::string edit_buffer_;
    std::size_t edit_cursor_ = 0;
    std::string edit_error_;
    RunPrompt prompt_ = RunPrompt::None;

    // Output panel of the last run.
    std::unique_ptr<runner::JobRunner> job_;
    std::string job_command_line_;
    /// @brief Subcommand name of the last run.
    std::string job_command_;
    bool show_output_ = false;
    /// @brief Lines scrolled up from the end; 0 follows new output.
    std::size_t output_scroll_ = 0;
    /// @brief Output rows shown at the last render, for paging.
    int output_rows_ = 10;
    /// @brief Whether the last run was the `--dry-run` preview the menu starts before `add` or
    ///        `remove`.
    bool job_preview_ = false;
    /// @brief Whether the finished job's outcome was handled by `poll`.
    bool job_handled_ = true;
    /// @brief Whether the panel shows the summary, status, or report view instead of the output.
    bool show_summary_ = false;
    /// @brief Summary rows scrolled from the top.
    std::size_t summary_scroll_ = 0;
    /// @brief `rows a-b of n` of the summary at the last render, or empty when it fits.
    std::string summary_position_;

    // Status and report views of the last successful `status` or `report` run.
    std::optional<runner::BuildStatusReport> status_view_;
    std::optional<runner::BuildReport> report_view_;
    StatusFilter status_filter_ = StatusFilter::Pending;
    ReportSort report_sort_ = ReportSort::PlanOrder;
    bool report_measured_only_ = false;
    /// @brief Selected row of the view and the first row shown.
    std::size_t view_cursor_ = 0;
    std::size_t view_first_ = 0;
    /// @brief Rows of the view's table at the last render, for paging.
    std::size_t view_rows_ = 10;
    /// @brief `--logs` of the last run, for opening a package log.
    std::string job_log_dir_;

    // Build plan freshness, checked when the page is drawn after a change.
    std::optional<core::PlanFreshness> plan_freshness_;
    std::string plan_freshness_dir_;

    // Build dashboard and pre-flight.
    std::unique_ptr<BuildDashboard> dashboard_;
    bool show_dashboard_ = false;
    std::optional<std::vector<PreflightCheck>> preflight_;
    std::unique_ptr<runner::JobRunner> doctor_job_;
    DoctorResult doctor_;
    /// @brief `doctor` arguments of `doctor_job_` (preflight_doctor_arguments()).
    std::vector<std::string> doctor_arguments_;

    /// @brief Changes "Save as default" asks about.
    std::vector<DefaultChange> pending_defaults_;

    // Workflow view, the start view of the tab.
    bool show_home_ = true;
    bool home_loaded_ = false;
    std::optional<std::size_t> home_cursor_;
    std::vector<std::string> home_books_;
    std::vector<std::string> home_missing_books_;

    // Run history.
    bool show_history_ = false;
    std::vector<RunRecord> history_;
    std::size_t history_cursor_ = 0;
    mutable std::size_t history_first_ = 0;
    mutable ftxui::Box history_box_;
    /// @brief Log of the selected run, shown full-page with `v` in the history.
    LogViewer history_log_;
    bool show_history_log_ = false;
    /// @brief Start time (Unix ms) and arguments of the last job, for its history record.
    std::int64_t job_started_ms_ = 0;
    std::vector<std::string> job_arguments_;

    // Plan-node (--break-at) and installed-package pickers.
    bool picking_ = false;
    std::size_t picker_option_ = 0;
    std::vector<PlanNodeChoice> picker_nodes_;
    std::string picker_query_;
    std::size_t picker_cursor_ = 0;
};

} // namespace alfs::tui
