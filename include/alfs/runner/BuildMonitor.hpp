#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

namespace alfs::runner
{

/// @brief Event file the menu gives a detached `build` (`--events`), relative to the log directory.
inline constexpr const char *kBuildEventsFile = "events.jsonl";

/// @brief Standard output and error of a detached `build`, relative to the log directory.
inline constexpr const char *kBuildOutputFile = "build-output.log";

/// @brief State of one package in a followed build.
enum class PackageRunStatus : std::uint8_t
{
    /// @brief Not reached yet.
    Pending,
    /// @brief Being built.
    Running,
    /// @brief Built in this run, or completed in the checkpoint before it.
    Done,
    /// @brief Failed (or interrupted) in this run.
    Failed,
    /// @brief Skipped by `--resume` because it is complete and unchanged.
    Skipped
};

/// @brief One package of a followed build.
struct MonitoredPackage
{
    /// @brief Plan node ID.
    std::string id;
    /// @brief Package title.
    std::string name;
    /// @brief Plan estimate.
    double estimated_sbu = 0.0;
    /// @brief Current state.
    PackageRunStatus status = PackageRunStatus::Pending;
    /// @brief Measured wall-clock seconds, once finished or failed, or from the earlier run.
    std::optional<std::int64_t> seconds;
    /// @brief Measured SBU, once the run has an SBU calibration.
    std::optional<double> sbu;
    /// @brief Peak memory of the largest process (KiB).
    std::optional<std::int64_t> peak_rss_kb;
    /// @brief The measurements come from an earlier run (a package `--resume` skipped).
    bool previous = false;
    /// @brief Package log, or empty in a dry run.
    std::string log;
};

/// @brief Overall state of a followed build.
enum class BuildRunState : std::uint8_t
{
    /// @brief No build in the event file.
    None,
    /// @brief The build process is running.
    Running,
    /// @brief Every package was built.
    Succeeded,
    /// @brief Stopped at a breakpoint or by request; `--resume` continues.
    Stopped,
    /// @brief A package or a build phase failed.
    Failed,
    /// @brief The process is gone without a `finished` event (killed, crashed, or power loss).
    Interrupted
};

/// @brief What a followed build looks like now, built from its events.
struct BuildView
{
    BuildRunState state = BuildRunState::None;
    /// @brief Process ID of the build (also its process group when started by the menu).
    pid_t pid = 0;
    /// @brief Full argument vector of the build.
    std::vector<std::string> argv;
    /// @brief Packages in plan order (from `build_started`).
    std::vector<MonitoredPackage> packages;
    /// @brief Node being processed and its step, from the last `progress` event.
    std::string current_node;
    std::string step;
    std::size_t done = 0;
    std::size_t total = 0;
    std::int64_t elapsed_seconds = 0;
    std::optional<std::int64_t> eta_seconds;
    /// @brief `time_ms` of the `started` event and of the last `progress` event.
    std::int64_t started_ms = 0;
    std::int64_t progress_ms = 0;
    /// @brief `time_ms` of the last event.
    std::int64_t last_event_ms = 0;
    /// @brief Largest package peak memory so far and the package that had it.
    std::int64_t peak_rss_kb = 0;
    std::string peak_node;
    /// @brief Rootfs size after the last finished package (MiB).
    std::optional<double> rootfs_mb;
    /// @brief Plan estimate of the installed size (MiB).
    double estimated_disk_mb = 0.0;
    std::string rootfs;
    std::string log_dir;
    bool dry_run = false;
    bool resume = false;
    /// @brief Reason of `build_stopped` (`interrupted`, `stop-after-package`, `break-at`) and the
    ///        node that did not run.
    std::string stop_reason;
    std::string stop_node;
    /// @brief Last failed package and its log.
    std::string failed_node;
    std::string failed_log;
    /// @brief Phase of the failure (`sources` when its sources could not be prepared,
    ///        empty for a failed command) and the reason the runner reported.
    std::string failed_phase;
    std::string failed_error;
    /// @brief Exit code from `finished`.
    std::optional<int> exit_code;
    /// @brief Last `error` message.
    std::string error;
};

/// @brief Follows a `build` through its JSON-lines event file.
///
/// @details Reads only complete lines that were added since the last call, so a
/// build can be followed while it writes, and the whole file can be replayed
/// when attaching later. A `started` event begins a new run (earlier runs in
/// the same file are forgotten). A run without `finished` whose process is
/// gone counts as `Interrupted`.
class BuildMonitor
{
public:
    /// @brief Creates a monitor; nothing is read yet.
    /// @param events_file Event file of the build.
    /// @throws None.
    explicit BuildMonitor(std::filesystem::path events_file);

    /// @brief Reads new events and checks that a running build still exists.
    /// @return True when the view changed.
    /// @throws None. An unreadable file leaves the view unchanged.
    bool update();

    /// @brief Applies one event (used by `update`; public for tests).
    /// @param event Parsed event.
    /// @throws None. Unknown events and fields are ignored; a field of the wrong type
    ///         ends the event there (what came before it stays applied).
    void apply(const nlohmann::json &event);

    /// @brief Returns the current view.
    /// @return View.
    /// @throws None.
    [[nodiscard]] const BuildView &view() const;

    /// @brief Returns the event file.
    /// @return Path given to the constructor.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &events_file() const;

private:
    void apply_fields(const nlohmann::json &event);
    MonitoredPackage *find_package(const std::string &id);
    void apply_package_event(const std::string &type, const nlohmann::json &event);
    void apply_finished(const nlohmann::json &event);

    std::filesystem::path events_file_;
    std::uintmax_t offset_ = 0;
    /// @brief Device and inode of the file read so far; a new file starts over.
    dev_t device_ = 0;
    ino_t inode_ = 0;
    std::string partial_;
    BuildView view_;
};

/// @brief Names a package state for the dashboard.
/// @param status State.
/// @return One-character icon: `·` pending, `▶` running, `✓` done, `✗` failed, `↷` skipped.
/// @throws None.
[[nodiscard]] const char *package_status_icon(PackageRunStatus status);

/// @brief Describes a build state in a few words.
/// @param state State.
/// @return `running`, `finished`, `stopped`, `failed`, `interrupted`, or `no build`.
/// @throws None.
[[nodiscard]] std::string build_state_name(BuildRunState state);

/// @brief Says in one sentence where a failed build stopped.
///
/// @details Names the failed package and its place in the plan
/// (`Failed preparing sources for blfs:keyutils (package 131/397)` or
/// `blfs:gcc failed (package 40/397)`). Without a failed package it tells
/// whether any package had finished and adds the build's last error.
///
/// @param view Followed build.
/// @return The sentence, without a final period.
/// @throws None.
[[nodiscard]] std::string describe_build_failure(const BuildView &view);

/// @brief Adds up the build time earlier runs measured for the packages a resumed run skipped.
///
/// @details The packages' own times from the checkpoint, as `report` sums them:
/// time between packages and failed attempts of earlier runs is not counted.
///
/// @param view Followed build.
/// @return Seconds; 0 when no skipped package carries an earlier time.
/// @throws None.
[[nodiscard]] std::int64_t earlier_build_seconds(const BuildView &view);

} // namespace alfs::runner
