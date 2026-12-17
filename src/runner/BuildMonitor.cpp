#include "alfs/runner/BuildMonitor.hpp"

#include "alfs/runner/DetachedProcess.hpp"
#include "alfs/runner/EventStream.hpp"

#include <algorithm>
#include <fstream>
#include <system_error>
#include <utility>

#include <sys/stat.h>

namespace alfs::runner
{

namespace
{
/// @brief Maps a checkpoint or `build_started` status to a package state.
/// @param status `completed`, `failed`, `building`, or anything else.
/// @return `Done`, `Failed`, `Pending` (a half-built package is built again).
/// @throws None.
PackageRunStatus checkpoint_status(const std::string &status)
{
    if (status == "completed")
    {
        return PackageRunStatus::Done;
    }
    return status == "failed" ? PackageRunStatus::Failed : PackageRunStatus::Pending;
}

/// @brief Reads an optional integer field.
/// @param event Event.
/// @param key Field.
/// @return Value, or nothing when absent or not a number.
/// @throws None.
std::optional<std::int64_t> optional_integer(const nlohmann::json &event, const char *key)
{
    const auto found = event.find(key);
    if (found == event.end() || !found->is_number())
    {
        return std::nullopt;
    }
    return found->get<std::int64_t>();
}
} // namespace

BuildMonitor::BuildMonitor(std::filesystem::path events_file)
    : events_file_(std::move(events_file))
{
}

const BuildView &BuildMonitor::view() const
{
    return view_;
}

const std::filesystem::path &BuildMonitor::events_file() const
{
    return events_file_;
}

bool BuildMonitor::update()
{
    bool changed = false;
    struct stat status{};
    const bool exists = ::stat(events_file_.c_str(), &status) == 0;
    const auto size = exists ? static_cast<std::uintmax_t>(status.st_size) : std::uintmax_t{0};
    const bool replaced = exists && offset_ > 0 &&
                          (status.st_dev != device_ || status.st_ino != inode_ || size < offset_);
    if (replaced)
    {
        // Another build wrote a new file (renamed in place, or truncated and
        // rewritten, even to a larger size): start over.
        offset_ = 0;
        partial_.clear();
        view_ = BuildView{};
        changed = true;
    }
    if (exists)
    {
        device_ = status.st_dev;
        inode_ = status.st_ino;
    }
    if (exists && size > offset_)
    {
        std::ifstream input(events_file_, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(offset_));
        std::string chunk(static_cast<std::size_t>(size - offset_), '\0');
        input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        chunk.resize(static_cast<std::size_t>(input.gcount()));
        offset_ += chunk.size();
        partial_ += chunk;
        std::size_t start = 0;
        for (std::size_t end = partial_.find('\n'); end != std::string::npos;
             end = partial_.find('\n', start))
        {
            if (const std::optional<nlohmann::json> event =
                    parse_event_line(std::string_view(partial_).substr(start, end - start)))
            {
                apply(*event);
                changed = true;
            }
            start = end + 1;
        }
        partial_.erase(0, start);
    }
    if (view_.state == BuildRunState::Running && view_.pid > 0 && !process_alive(view_.pid))
    {
        view_.state = BuildRunState::Interrupted;
        changed = true;
    }
    return changed;
}

void BuildMonitor::apply(const nlohmann::json &event)
{
    try
    {
        apply_fields(event);
    }
    catch (const nlohmann::json::exception &)
    {
        // Ignored: a field of the wrong type (a null pid, an argv of numbers):
        // the rest of this event is lost, not the dashboard.
    }
}

/// @brief Applies one event's fields to the view.
/// @param event Event.
/// @throws nlohmann::json::exception If a field has the wrong type (`apply` catches it).
void BuildMonitor::apply_fields(const nlohmann::json &event)
{
    const std::string type = event.value("event", std::string{});
    view_.last_event_ms = event.value("time_ms", view_.last_event_ms);
    if (type == "started")
    {
        view_ = BuildView{};
        view_.state = BuildRunState::Running;
        view_.pid = event.value("pid", 0);
        view_.argv = event.value("argv", std::vector<std::string>{});
        view_.started_ms = event.value("time_ms", std::int64_t{0});
        view_.last_event_ms = view_.started_ms;
    }
    else if (type == "build_started")
    {
        view_.rootfs = event.value("rootfs", std::string{});
        view_.log_dir = event.value("log_dir", std::string{});
        view_.dry_run = event.value("dry_run", false);
        view_.resume = event.value("resume", false);
        view_.estimated_disk_mb = event.value("estimated_disk_mb", 0.0);
        view_.packages.clear();
        for (const nlohmann::json &node : event.value("nodes", nlohmann::json::array()))
        {
            if (!node.is_object())
            {
                continue;
            }
            MonitoredPackage package;
            package.id = node.value("id", std::string{});
            package.name = node.value("name", std::string{});
            package.estimated_sbu = node.value("estimated_sbu", 0.0);
            package.status = checkpoint_status(node.value("status", std::string{}));
            view_.packages.push_back(std::move(package));
        }
        view_.total = view_.packages.size();
    }
    else if (type == "progress")
    {
        view_.done = event.value("done", view_.done);
        view_.total = event.value("total", view_.total);
        view_.current_node = event.value("node_id", std::string{});
        view_.step = event.value("step", std::string{});
        view_.elapsed_seconds = event.value("elapsed_seconds", view_.elapsed_seconds);
        view_.eta_seconds = optional_integer(event, "eta_seconds");
        view_.progress_ms = event.value("time_ms", std::int64_t{0});
    }
    else if (type.starts_with("package_"))
    {
        apply_package_event(type, event);
    }
    else if (type == "build_stopped")
    {
        view_.stop_reason = event.value("reason", std::string{});
        view_.stop_node = event.value("node_id", std::string{});
    }
    else if (type == "message" && event.value("level", std::string{}) == "error")
    {
        view_.error = event.value("text", std::string{});
    }
    else if (type == "finished")
    {
        apply_finished(event);
    }
}

/// @brief Applies `package_started`, `package_finished`, `package_failed`, or `package_skipped`.
/// @param type Event type.
/// @param event Event.
/// @throws nlohmann::json::exception If a field has the wrong type (`apply` catches it).
void BuildMonitor::apply_package_event(const std::string &type, const nlohmann::json &event)
{
    const std::string id = event.value("node_id", std::string{});
    MonitoredPackage *package = find_package(id);
    if (package == nullptr)
    {
        MonitoredPackage added;
        added.id = id;
        added.name = event.value("name", std::string{});
        view_.packages.push_back(std::move(added));
        package = &view_.packages.back();
    }
    package->log = event.value("log", package->log);
    if (type == "package_started")
    {
        package->status = PackageRunStatus::Running;
        return;
    }
    package->previous = event.value("previous", false);
    package->seconds = optional_integer(event, "seconds");
    package->peak_rss_kb = optional_integer(event, "peak_rss_kb");
    if (const auto sbu = event.find("sbu"); sbu != event.end() && sbu->is_number())
    {
        package->sbu = sbu->get<double>();
    }
    if (package->peak_rss_kb && *package->peak_rss_kb > view_.peak_rss_kb)
    {
        view_.peak_rss_kb = *package->peak_rss_kb;
        view_.peak_node = id;
    }
    if (const auto rootfs = event.find("rootfs_mb"); rootfs != event.end() && rootfs->is_number())
    {
        view_.rootfs_mb = rootfs->get<double>();
    }
    if (type == "package_skipped")
    {
        package->status = PackageRunStatus::Skipped;
        return;
    }
    if (type == "package_failed")
    {
        package->status = PackageRunStatus::Failed;
        view_.failed_node = id;
        view_.failed_log = package->log;
        view_.failed_phase = event.value("phase", std::string{});
        view_.failed_error = event.value("error", std::string{});
        return;
    }
    package->status = PackageRunStatus::Done;
}

/// @brief Applies `finished`: the outcome of the run.
/// @param event Event.
/// @throws nlohmann::json::exception If a field has the wrong type (`apply` catches it).
void BuildMonitor::apply_finished(const nlohmann::json &event)
{
    view_.exit_code = event.value("exit_code", 1);
    view_.current_node.clear();
    view_.step.clear();
    if (*view_.exit_code == 0)
    {
        view_.state = view_.stop_reason.empty() ? BuildRunState::Succeeded : BuildRunState::Stopped;
    }
    else
    {
        view_.state =
            view_.stop_reason == "interrupted" ? BuildRunState::Stopped : BuildRunState::Failed;
    }
    for (MonitoredPackage &package : view_.packages)
    {
        if (package.status == PackageRunStatus::Running)
        {
            package.status = PackageRunStatus::Failed;
        }
    }
}

/// @brief Finds a package by node ID.
/// @param id Node ID.
/// @return Package, or null.
/// @throws None.
MonitoredPackage *BuildMonitor::find_package(const std::string &id)
{
    const auto found = std::ranges::find(view_.packages, id, &MonitoredPackage::id);
    return found == view_.packages.end() ? nullptr : &*found;
}

const char *package_status_icon(PackageRunStatus status)
{
    switch (status)
    {
    case PackageRunStatus::Running:
        return "▶";
    case PackageRunStatus::Done:
        return "✓";
    case PackageRunStatus::Failed:
        return "✗";
    case PackageRunStatus::Skipped:
        return "↷";
    default:
        return "·";
    }
}

std::int64_t earlier_build_seconds(const BuildView &view)
{
    std::int64_t seconds = 0;
    for (const MonitoredPackage &package : view.packages)
    {
        if (package.previous && package.status == PackageRunStatus::Skipped && package.seconds)
        {
            seconds += std::max<std::int64_t>(0, *package.seconds);
        }
    }
    return seconds;
}

std::string describe_build_failure(const BuildView &view)
{
    const auto failed = std::ranges::find(view.packages, view.failed_node, &MonitoredPackage::id);
    const std::size_t total = view.total > 0 ? view.total : view.packages.size();
    if (!view.failed_node.empty())
    {
        std::string place;
        if (failed != view.packages.end())
        {
            const auto index = static_cast<std::size_t>(failed - view.packages.begin()) + 1;
            place = " (package " + std::to_string(index) + "/" + std::to_string(total) + ")";
        }
        if (view.failed_phase == "sources")
            return "Failed preparing sources for " + view.failed_node + place;
        return view.failed_node + " failed" + place;
    }
    const auto finished =
        std::ranges::count_if(view.packages,
                              [](const MonitoredPackage &package)
                              {
                                  return package.status == PackageRunStatus::Done ||
                                         package.status == PackageRunStatus::Skipped;
                              });
    std::string sentence = finished == 0 ? std::string("The build failed before its first package")
                                         : "The build failed after " + std::to_string(finished) +
                                               " of " + std::to_string(total) + " packages";
    if (!view.error.empty())
        sentence += ": " + view.error;
    return sentence;
}

std::string build_state_name(BuildRunState state)
{
    switch (state)
    {
    case BuildRunState::Running:
        return "running";
    case BuildRunState::Succeeded:
        return "finished";
    case BuildRunState::Stopped:
        return "stopped";
    case BuildRunState::Failed:
        return "failed";
    case BuildRunState::Interrupted:
        return "interrupted";
    default:
        return "no build";
    }
}

} // namespace alfs::runner
