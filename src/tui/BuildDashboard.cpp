#include "BuildDashboard.hpp"

#include "alfs/runner/DetachedProcess.hpp"
#include "alfs/runner/JobRunner.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <exception>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <system_error>

#include <unistd.h>

namespace alfs::tui
{
using ftxui::Event;
using runner::BuildRunState;
using runner::PackageRunStatus;

namespace
{
/// @brief Bytes read from the end of a log for its tail.
constexpr std::streamoff kTailBytes = std::streamoff{64} * 1024;

/// @brief Finds a program in `PATH`.
/// @param name Program name.
/// @return True when an executable file of that name is in `PATH`.
/// @throws None.
bool in_path(const std::string &name)
{
    const char *path = std::getenv("PATH"); // NOLINT(concurrency-mt-unsafe): UI thread only
    std::stringstream directories(path == nullptr ? "" : path);
    for (std::string directory; std::getline(directories, directory, ':');)
    {
        const std::filesystem::path candidate =
            std::filesystem::path(directory.empty() ? "." : directory) / name;
        if (::access(candidate.c_str(), X_OK) == 0)
        {
            return true;
        }
    }
    return false;
}

/// @brief Sends a signal to a process group, or to the process when it leads no group.
/// @param pid Process (and group) ID.
/// @param signal_number Signal.
/// @return True when the signal was sent.
/// @throws None.
bool signal_build(pid_t pid, int signal_number)
{
    if (pid <= 0)
    {
        return false;
    }
    return ::kill(-pid, signal_number) == 0 || ::kill(pid, signal_number) == 0;
}
} // namespace

std::vector<std::string> read_log_tail(const std::filesystem::path &path, std::size_t count)
{
    std::ifstream input(path, std::ios::binary);
    if (!input || count == 0)
    {
        return {};
    }
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    const std::streamoff start = std::max<std::streamoff>(0, size - kTailBytes);
    input.seekg(start);
    std::string line;
    if (start > 0)
    {
        std::getline(input, line); // a partial first line
    }
    std::deque<std::string> lines;
    while (std::getline(input, line))
    {
        lines.push_back(runner::sanitize_output_line(line));
        if (lines.size() > count)
        {
            lines.pop_front();
        }
    }
    return {lines.begin(), lines.end()};
}

BuildDashboard::BuildDashboard(std::filesystem::path log_dir, std::function<void()> request_redraw)
    : log_dir_(std::move(log_dir))
    , request_redraw_(std::move(request_redraw))
    , monitor_(events_file())
{
}

BuildDashboard::~BuildDashboard() = default;

std::filesystem::path BuildDashboard::events_file() const
{
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(log_dir_, error);
    return (error ? log_dir_ : absolute) / runner::kBuildEventsFile;
}

const runner::BuildView &BuildDashboard::view() const
{
    return monitor_.view();
}

bool BuildDashboard::running() const
{
    return view().state == BuildRunState::Running;
}

std::optional<std::string> BuildDashboard::start(const std::string &program,
                                                 const std::vector<std::string> &arguments)
{
    const std::filesystem::path events = events_file();
    std::vector<std::string> argv = {program, "--events", events.string()};
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    try
    {
        std::filesystem::create_directories(events.parent_path());
        std::filesystem::remove(events);
        const std::filesystem::path output = events.parent_path() / runner::kBuildOutputFile;
        std::filesystem::remove(output);
        static_cast<void>(runner::start_detached(argv, output));
    }
    catch (const std::exception &error)
    {
        return std::string("Cannot start the build: ") + error.what();
    }
    monitor_ = runner::BuildMonitor(events);
    following_ = true;
    stop_presses_ = 0;
    stop_after_requested_ = false;
    cursor_.reset();
    message_.clear();
    start_timer();
    return std::nullopt;
}

void BuildDashboard::attach()
{
    monitor_ = runner::BuildMonitor(events_file());
    monitor_.update();
    following_ = running();
    stop_presses_ = 0;
    stop_after_requested_ = false;
    cursor_.reset();
    message_.clear();
    if (following_)
    {
        start_timer();
    }
}

bool BuildDashboard::poll()
{
    const bool was_running = running();
    const bool changed = monitor_.update();
    // The second branch: the build ended before the first poll saw it running.
    if (following_ && !running() && (was_running || view().state != BuildRunState::None))
    {
        following_ = false;
        timer_ = std::jthread();
        message_.clear(); // "Stopping..." and the like are answered by the end state
        stop_after_requested_ = false;
        notify_end();
    }
    return changed;
}

/// @brief Starts the timer that redraws the screen twice a second while a build is followed.
/// @throws None. Without a timer thread the dashboard still updates on key presses.
void BuildDashboard::start_timer()
{
    try
    {
        timer_ = std::jthread(
            [redraw = request_redraw_](const std::stop_token &stop)
            {
                std::mutex mutex;
                std::condition_variable_any wake;
                std::unique_lock lock(mutex);
                while (true)
                {
                    static_cast<void>(wake.wait_for(lock, stop, std::chrono::milliseconds(500),
                                                    [] { return false; }));
                    if (stop.stop_requested())
                    {
                        return;
                    }
                    if (redraw)
                    {
                        redraw();
                    }
                }
            });
    }
    catch (const std::system_error &)
    {
        timer_ = std::jthread();
    }
}

/// @brief Rings the terminal bell and shows a desktop notification about the ended build.
/// @throws None.
void BuildDashboard::notify_end() const
{
    std::cout << '\a' << std::flush;
    if (!in_path("notify-send"))
    {
        return;
    }
    const runner::BuildView &build = view();
    std::string body = "Build " + runner::build_state_name(build.state);
    if (!build.failed_node.empty() && build.state == BuildRunState::Failed)
    {
        body += ": " + build.failed_node;
    }
    try
    {
        static_cast<void>(runner::start_detached(
            {"notify-send", "--app-name=alfs-builder", "alfs-builder", body}, "/dev/null"));
    }
    catch (const std::exception &error)
    {
        // A missing notification daemon is not an error of the build; the bell rang already.
        static_cast<void>(error);
    }
}

/// @brief Stops the build: `SIGINT` to its process group, `SIGTERM` on the second press.
/// @throws None.
void BuildDashboard::stop()
{
    if (!running())
    {
        message_ = "No build is running.";
        return;
    }
    const bool force = stop_presses_++ > 0;
    if (!signal_build(view().pid, force ? SIGTERM : SIGINT))
    {
        message_ = "Cannot signal pid " + std::to_string(view().pid) + ".";
        return;
    }
    message_ = force ? "Terminating the build (SIGTERM)."
                     : "Stopping: the current package is interrupted and recorded; Resume (r) "
                       "continues. Press s again to terminate.";
}

/// @brief Asks the build to stop at the next package boundary (`SIGUSR1`).
/// @throws None.
void BuildDashboard::stop_after_package()
{
    if (!running())
    {
        message_ = "No build is running.";
        return;
    }
    if (::kill(view().pid, SIGUSR1) != 0)
    {
        message_ = "Cannot signal pid " + std::to_string(view().pid) + ".";
        return;
    }
    stop_after_requested_ = true;
    message_ =
        "The build stops after " +
        (view().current_node.empty() ? std::string("the current package") : view().current_node) +
        "; Resume (r) continues.";
}

/// @brief Returns the package row the arrows chose, or the one being built, failed, or last done.
/// @return Index into the package list (0 when it is empty).
/// @throws None.
std::size_t BuildDashboard::focused_package() const
{
    const std::vector<runner::MonitoredPackage> &packages = view().packages;
    if (packages.empty())
    {
        return 0;
    }
    if (cursor_)
    {
        return std::min(*cursor_, packages.size() - 1);
    }
    for (const PackageRunStatus wanted : {PackageRunStatus::Running, PackageRunStatus::Failed})
    {
        const auto found = std::ranges::find(packages, wanted, &runner::MonitoredPackage::status);
        if (found != packages.end())
        {
            return static_cast<std::size_t>(found - packages.begin());
        }
    }
    std::size_t last = 0;
    for (std::size_t index = 0; index < packages.size(); ++index)
    {
        if (packages[index].status != PackageRunStatus::Pending)
        {
            last = index;
        }
    }
    return last;
}

/// @brief Chooses the log the right-hand panel shows.
/// @return Log of the focused package, or the build's own output when it has none.
/// @throws None.
std::filesystem::path BuildDashboard::log_to_show() const
{
    const std::vector<runner::MonitoredPackage> &packages = view().packages;
    if (!packages.empty())
    {
        const runner::MonitoredPackage &package = packages[focused_package()];
        if (!package.log.empty() && package.status != PackageRunStatus::Pending)
        {
            return package.log;
        }
    }
    return events_file().parent_path() / runner::kBuildOutputFile;
}

DashboardAction BuildDashboard::handle_event(
    const Event &event, const std::function<void(const std::filesystem::path &)> &open_in_pager)
{
    const std::size_t count = view().packages.size();
    const std::size_t focused = focused_package();
    if (event == Event::Escape || event == Event::Backspace || event == Event::Character('q'))
    {
        return DashboardAction::Back;
    }
    if (event == Event::Character('s'))
    {
        stop();
    }
    else if (event == Event::Character('p'))
    {
        stop_after_package();
    }
    else if (event == Event::Character('r') && !running())
    {
        return DashboardAction::Resume;
    }
    else if (event == Event::Character('t') &&
             (view().state == BuildRunState::Failed || view().state == BuildRunState::Interrupted))
    {
        return DashboardAction::Retry;
    }
    else if (event == Event::Character('v') && !running())
    {
        return DashboardAction::Report;
    }
    else if (event == Event::Character('l') && open_in_pager)
    {
        open_in_pager(log_to_show());
    }
    else if ((event == Event::ArrowUp || event == Event::Character('k')) && count > 0)
    {
        cursor_ = focused > 0 ? focused - 1 : 0;
    }
    else if ((event == Event::ArrowDown || event == Event::Character('j')) && count > 0)
    {
        cursor_ = std::min(focused + 1, count - 1);
    }
    else if ((event == Event::PageUp || event == Event::PageDown) && count > 0)
    {
        constexpr std::size_t kPage = 10;
        cursor_ = event == Event::PageUp ? focused - std::min(focused, kPage)
                                         : std::min(focused + kPage, count - 1);
    }
    else if (event == Event::End || event == Event::Character('f') ||
             event == Event::Character('G'))
    {
        cursor_.reset();
    }
    return DashboardAction::None;
}

std::vector<std::pair<std::string, std::string>> BuildDashboard::key_hints() const
{
    if (running())
    {
        return {{"s", "Stop"},     {"p", "Stop after package"},
                {"l", "Open log"}, {"Up/Down", "Package"},
                {"End", "Follow"}, {"Esc", "Back (keeps running)"}};
    }
    std::vector<std::pair<std::string, std::string>> hints = {{"r", "Resume"},
                                                              {"l", "Open log"},
                                                              {"v", "Report"},
                                                              {"Up/Down", "Package"},
                                                              {"Esc", "Back"}};
    if (view().state == BuildRunState::Failed || view().state == BuildRunState::Interrupted)
    {
        hints.insert(hints.begin(), {"t", "Retry"});
    }
    return hints;
}

} // namespace alfs::tui
