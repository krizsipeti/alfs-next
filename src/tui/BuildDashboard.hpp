#pragma once
// Internal to src/tui: the live dashboard of a `build` run on the Commands tab.
#include "alfs/runner/BuildMonitor.hpp"
#include "alfs/tui/LogViewer.hpp"

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/types.h>

namespace alfs::tui
{

/// @brief What the Commands page has to do after a dashboard key.
enum class DashboardAction : std::uint8_t
{
    /// @brief Nothing.
    None,
    /// @brief Leave the dashboard; the build keeps running.
    Back,
    /// @brief Run the followed build's command again with `--resume` (the `build` form when the
    ///        command is unknown).
    Resume,
    /// @brief Rebuild only the failed package: the followed build's command with `--resume` and
    ///        `--break-at` the package after it.
    Retry,
    /// @brief Run `report` for the followed build's plan, rootfs, and logs.
    Report
};

/// @brief Live view of a detached `build`: progress, packages, log tail, and controls.
///
/// @details `start` runs `alfs-builder --events <log dir>/events.jsonl build ...`
/// detached (`runner::start_detached`), so closing the menu does not stop it;
/// the dashboard only follows the event file (`runner::BuildMonitor`) and the
/// package logs. The log pane is a `LogViewer` over the focused package's log
/// (or `build-output.log`): `Tab` moves the keyboard between the package list
/// and the log pane, `Enter` on the list opens the log full-width, and `Esc`
/// goes back to the list. `attach` follows a build that was started earlier, also one
/// started from a terminal with the same `--events` file. While a build runs,
/// a timer asks for a redraw twice a second. Stop sends `SIGINT` to the
/// build's process group (a second Stop sends `SIGTERM`), Stop after package
/// sends `SIGUSR1` to the build. When a followed build ends, the dashboard
/// rings the terminal bell and calls `notify-send` when it is installed.
class BuildDashboard
{
public:
    /// @brief Creates a dashboard for the builds that log to @p log_dir.
    /// @param log_dir Build log directory (`./logs`).
    /// @param request_redraw Thread-safe callback that redraws the screen.
    /// @throws None.
    BuildDashboard(std::filesystem::path log_dir, std::function<void()> request_redraw);

    BuildDashboard(const BuildDashboard &) = delete;
    BuildDashboard &operator=(const BuildDashboard &) = delete;
    BuildDashboard(BuildDashboard &&) = delete;
    BuildDashboard &operator=(BuildDashboard &&) = delete;

    /// @brief Stops the redraw timer; a running build is left running.
    /// @throws None.
    ~BuildDashboard();

    /// @brief Starts a detached build and follows it.
    /// @param program `alfs-builder` executable.
    /// @param arguments `build` and its options.
    /// @return Error message, or nothing when the build started.
    /// @throws None.
    std::optional<std::string> start(const std::string &program,
                                     const std::vector<std::string> &arguments);

    /// @brief Reads the event file from the start and follows the build in it.
    /// @throws None.
    void attach();

    /// @brief Reads new events; rings and notifies when a followed build ended.
    /// @return True when the view changed.
    /// @throws None.
    bool poll();

    /// @brief Returns the followed build.
    /// @return View (state `None` before `attach` or `start`).
    /// @throws None.
    [[nodiscard]] const runner::BuildView &view() const;

    /// @brief Tells whether the followed build is running.
    /// @return True while its process runs.
    /// @throws None.
    [[nodiscard]] bool running() const;

    /// @brief Returns the event file the menu's builds write.
    /// @return `<log dir>/events.jsonl`.
    /// @throws None.
    [[nodiscard]] std::filesystem::path events_file() const;

    /// @brief Renders the dashboard.
    /// @param height Rows available.
    /// @return Dashboard element.
    /// @throws None.
    ftxui::Element render(int height);

    /// @brief Handles a key.
    /// @param event Key event.
    /// @param open_in_pager Runs a pager on a file with the terminal restored.
    /// @return What the Commands page has to do.
    /// @throws None.
    DashboardAction
    handle_event(const ftxui::Event &event,
                 const std::function<void(const std::filesystem::path &)> &open_in_pager);

    /// @brief Returns the key hints.
    /// @return Key and description pairs.
    /// @throws None.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> key_hints() const;

    /// @brief Tells whether the log pane's search prompt takes the typed keys.
    /// @return True while the prompt is open.
    /// @throws None.
    [[nodiscard]] bool log_prompting() const;

private:
    void stop();
    void stop_after_package();
    void notify_end() const;
    void start_timer();
    [[nodiscard]] std::size_t focused_package() const;
    [[nodiscard]] std::filesystem::path log_to_show() const;
    ftxui::Element render_header() const;
    ftxui::Element render_packages(int rows) const;
    ftxui::Element render_log(int rows);
    bool handle_log_event(const ftxui::Event &event);
    bool handle_mouse(const ftxui::Event &event);
    ftxui::Element render_footer() const;

    std::filesystem::path log_dir_;
    std::function<void()> request_redraw_;
    runner::BuildMonitor monitor_;
    bool following_ = false;
    /// @brief Program started by start(), until its events report a state; 0 otherwise.
    pid_t launched_pid_ = 0;
    /// @brief Number of Stop presses for the current run (the second one sends `SIGTERM`).
    int stop_presses_ = 0;
    bool stop_after_requested_ = false;
    /// @brief Package row chosen with the arrows; empty follows the current package.
    std::optional<std::size_t> cursor_;
    std::string message_;
    /// @brief Log pane: its view, whether it has the keyboard, and whether it fills the width.
    LogViewer log_viewer_;
    bool log_focused_ = false;
    bool log_full_ = false;
    /// @brief Screen areas of the two columns at the last render (for the mouse wheel).
    ftxui::Box packages_box_;
    ftxui::Box log_box_;
    std::jthread timer_;
};

} // namespace alfs::tui
