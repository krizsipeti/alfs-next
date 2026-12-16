#pragma once

#include "alfs/core/BuildPlan.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>

namespace alfs::runner
{

/// @brief How `build` shows its progress.
enum class ProgressMode : std::uint8_t
{
    /// @brief No progress output (dry runs).
    Off,
    /// @brief One `[PROGRESS]` line when each package starts (no terminal, or `--verbose`).
    Lines,
    /// @brief A status line kept at the bottom of the terminal and redrawn every second.
    Live
};

/// @brief What the progress display shows at one moment.
struct ProgressSnapshot
{
    /// @brief Plan nodes finished (built or skipped) so far.
    std::size_t done = 0;
    /// @brief Plan nodes in the run.
    std::size_t total = 0;
    /// @brief Node being processed; empty between nodes.
    std::string node_id;
    /// @brief Current step of that node, such as `configure 2/5`; may be empty.
    std::string step;
    /// @brief Wall-clock seconds since the run started.
    std::int64_t elapsed_seconds = 0;
    /// @brief Estimated seconds until the run ends, when an SBU calibration exists.
    std::optional<std::int64_t> eta_seconds;
};

/// @brief Formats a duration as `H:MM:SS` (or `M:SS` below one hour).
///
/// @param seconds Duration; negative values count as zero.
/// @return Clock text.
/// @throws None.
[[nodiscard]] std::string format_clock(std::int64_t seconds);

/// @brief Formats the progress status line.
///
/// @details Shows `[#####-----] done/total node (step) elapsed ETA` and cuts
/// the text to @p width columns so the line never wraps.
///
/// @param snapshot Progress to show.
/// @param width Terminal columns available; values below 20 count as 20.
/// @return Status line without a line break.
/// @throws None.
[[nodiscard]] std::string format_progress_line(const ProgressSnapshot &snapshot, std::size_t width);

/// @brief Chooses the progress mode for a build.
///
/// @param dry_run Whether the build only prints its plan.
/// @param verbose Whether package output is streamed to the terminal.
/// @param stdout_is_terminal Whether standard output is a terminal.
/// @return `Off` for dry runs, `Live` on a terminal without `--verbose`, else `Lines`.
/// @throws None.
[[nodiscard]] ProgressMode choose_progress_mode(bool dry_run, bool verbose,
                                                bool stdout_is_terminal);

/// @brief Tracks and shows the progress of one `build` run.
///
/// @details The remaining time is the plan's estimated SBU of the nodes not yet
/// done (nodes the checkpoint already lists as completed count as done)
/// times the seconds one SBU takes. That comes from the Binutils pass 1
/// measurement (in the checkpoint or of this run) and, until it exists, from
/// the measured time per estimated SBU of the packages built so far.
///
/// In `Live` mode `std::cout` and `std::cerr` are routed through a filter that
/// removes the status line before other output and draws it again after each
/// completed line, and a thread redraws it every second; the destructor clears
/// the line and restores both streams. Package logs are not touched, and
/// `--verbose` output never goes through `Live` mode.
///
/// In every mode, a node start, a step change, and a node end write a
/// `progress` event to `EventStream::process()` when it is open.
class BuildProgress
{
public:
    /// @brief Starts tracking a run.
    ///
    /// @param plan Plan whose execution order and SBU estimates are used.
    /// @param checkpoint_packages Package states of the loaded checkpoint (may be empty).
    /// @param mode Output mode; `Live` takes over `std::cout` and `std::cerr`.
    /// @throws std::system_error If the redraw thread cannot be started.
    BuildProgress(const core::BuildPlan &plan, const nlohmann::json &checkpoint_packages,
                  ProgressMode mode);

    /// @brief Stops the redraw thread, clears the status line, and restores the streams.
    /// @throws None.
    ~BuildProgress();

    BuildProgress(const BuildProgress &) = delete;
    BuildProgress &operator=(const BuildProgress &) = delete;
    BuildProgress(BuildProgress &&) = delete;
    BuildProgress &operator=(BuildProgress &&) = delete;

    /// @brief Marks the start of a plan node.
    /// @param node_id Node about to be built or skipped.
    /// @throws None.
    void start_node(const std::string &node_id);

    /// @brief Names the step that the current node runs now.
    /// @param step Text such as `configure 2/5`.
    /// @throws None.
    void set_step(std::string step);

    /// @brief Marks the current node as skipped, so its time does not calibrate the ETA.
    /// @throws None.
    void skip_node();

    /// @brief Marks the end of the current node.
    /// @throws None.
    void finish_node();

    /// @brief Returns what the display would show now.
    /// @return Current progress.
    /// @throws None.
    [[nodiscard]] ProgressSnapshot snapshot() const;

    /// @brief Returns how many seconds one SBU takes in this run.
    /// @return Binutils calibration, else the measured rate once enough SBU were built, else
    ///         nothing.
    /// @throws None.
    [[nodiscard]] std::optional<double> seconds_per_sbu() const;

    /// @brief Hides the status line while a command writes straight to the terminal.
    ///
    /// @details A sandbox run without a log file (chroot setup) or a verbose one
    /// (account scripts) writes to the terminal descriptor, past the stream
    /// filter. While a Pause exists the line is erased and not redrawn; it
    /// comes back when the last Pause ends.
    class Pause
    {
    public:
        /// @brief Erases the status line and stops redraws.
        /// @param progress Display to pause; nullptr pauses nothing.
        /// @throws None.
        explicit Pause(BuildProgress *progress);
        Pause(const Pause &) = delete;
        Pause &operator=(const Pause &) = delete;
        Pause(Pause &&) = delete;
        Pause &operator=(Pause &&) = delete;
        /// @brief Redraws the status line on a fresh line.
        /// @throws None.
        ~Pause();

    private:
        BuildProgress *progress_;
    };

private:
    class LineFilter;

    int sync_through(std::streambuf *target);

    [[nodiscard]] ProgressSnapshot snapshot_locked() const;
    void emit_progress() const;
    [[nodiscard]] std::optional<double> seconds_per_sbu_locked() const;
    void print_line_locked() const;
    void draw_locked();
    void erase_locked();
    void write_through(std::streambuf *target, std::string_view text);
    void redraw_loop(const std::stop_token &stop);

    using Clock = std::chrono::steady_clock;

    mutable std::mutex mutex_;
    ProgressMode mode_;
    std::size_t total_ = 0;
    std::size_t done_ = 0;
    std::map<std::string, double> estimated_sbu_;
    std::set<std::string> pending_nodes_;
    double remaining_sbu_ = 0.0;
    std::optional<double> calibrated_sbu_seconds_;
    double measured_seconds_ = 0.0;
    double measured_sbu_ = 0.0;
    Clock::time_point run_start_;
    Clock::time_point node_start_;
    std::string node_id_;
    std::string step_;
    bool node_skipped_ = false;

    // Live mode only.
    std::streambuf *terminal_ = nullptr;
    std::streambuf *error_terminal_ = nullptr;
    std::unique_ptr<LineFilter> out_filter_;
    std::unique_ptr<LineFilter> error_filter_;
    bool line_visible_ = false;
    bool at_line_start_ = true;
    int paused_ = 0;
    std::condition_variable_any wake_;
    std::jthread redraw_thread_;
};

} // namespace alfs::runner
