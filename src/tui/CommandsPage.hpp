#pragma once
// Internal to src/tui: the Commands tab of the configurator.
#include "alfs/core/Config.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/JobRunner.hpp"
#include "alfs/tui/CommandForm.hpp"

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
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
    /// @brief Reloads the book data the menu shows after `fetch` changed the checkouts.
    std::function<void()> books_fetched;
};

/// @brief Which question the page asks before running.
enum class RunPrompt : std::uint8_t
{
    /// @brief No question is open.
    None,
    /// @brief The command changes data (an option marked dangerous is set).
    Dangerous,
    /// @brief The command reads `distro.toml`, which differs from the menu's settings.
    UnsavedConfig
};

/// @brief The Commands tab: a form per `alfs-builder` subcommand and the output of the run.
///
/// @details The forms are generated from `core::command_catalog()`. Run starts
/// `alfs-builder --events fd:3 <command> ...` as a child process through
/// `runner::JobRunner`; the page never runs a command in-process. The output
/// panel shows the live output, the status, and the `step` events, a command's
/// `summary` event (totals and a scrollable warning list), and Stop sends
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

    /// @brief Tells whether the value dialog is open, so digits and letters must be typed.
    /// @return True while editing a value.
    /// @throws None.
    [[nodiscard]] bool editing() const;

    /// @brief Returns the key hints of the current view.
    /// @return Key and description pairs.
    /// @throws None.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> key_hints() const;

private:
    ftxui::Element render_command_list() const;
    ftxui::Element render_form() const;
    ftxui::Element render_form_row(const FormRow &row, bool focused) const;
    ftxui::Element render_option_value(std::size_t option) const;
    ftxui::Element render_output(int height);
    ftxui::Element render_output_header() const;
    ftxui::Element render_edit_dialog(ftxui::Element base) const;
    ftxui::Element render_confirm_dialog(ftxui::Element base) const;
    ftxui::Element render_plan_state() const;
    ftxui::Element render_summary(int rows);
    [[nodiscard]] std::vector<std::string> summary_rows() const;
    void refresh_plan_freshness();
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
    void save_and_run();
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
    /// @brief Whether the finished job's outcome was handled by `poll`.
    bool job_handled_ = true;
    /// @brief Whether the panel shows the `summary` event instead of the output.
    bool show_summary_ = false;
    /// @brief Summary rows scrolled from the top.
    std::size_t summary_scroll_ = 0;

    // Build plan freshness, checked when the page is drawn after a change.
    std::optional<core::PlanFreshness> plan_freshness_;
    std::string plan_freshness_dir_;
};

} // namespace alfs::tui
