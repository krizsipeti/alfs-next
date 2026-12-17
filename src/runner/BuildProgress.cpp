#include "alfs/runner/BuildProgress.hpp"
#include "alfs/core/JsonValues.hpp"

#include "alfs/runner/EventStream.hpp"

#include <algorithm>
#include <array>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <streambuf>
#include <utility>

#include <sys/ioctl.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
/// @brief Terminal sequence that returns to column 0 and clears the line.
constexpr std::string_view kClearLine = "\r\033[K";
/// @brief Number of cells of the bar in the status line.
constexpr std::size_t kBarCells = 20;
/// @brief Estimated SBU that must be measured before it calibrates the ETA.
constexpr double kMinimumMeasuredSbu = 0.5;

/// @brief Node IDs whose duration defines one SBU.
constexpr std::array<std::string_view, 2> kSbuReferenceNodes = {"lfs:ch-tools-binutils-pass1",
                                                                "mlfs:ch-tools-binutils-pass1"};

/// @brief Tells whether a node's duration defines one SBU.
/// @param node_id Plan node identifier.
/// @return True for Binutils pass 1 of LFS or MLFS.
/// @throws None.
bool is_sbu_reference(std::string_view node_id)
{
    return std::ranges::find(kSbuReferenceNodes, node_id) != kSbuReferenceNodes.end();
}

/// @brief Reads the SBU calibration that an earlier run stored in the checkpoint.
/// @param checkpoint_packages Package states of the checkpoint.
/// @return Seconds of a completed Binutils pass 1, if recorded.
/// @throws None.
std::optional<double> checkpoint_sbu_seconds(const nlohmann::json &checkpoint_packages)
{
    for (const std::string_view node_id : kSbuReferenceNodes)
    {
        const auto state = checkpoint_packages.find(std::string(node_id));
        if (state == checkpoint_packages.end() || !state->is_object() ||
            state->value("status", std::string()) != "completed")
        {
            continue;
        }
        const auto elapsed = state->find("elapsed_seconds");
        if (elapsed != state->end() && elapsed->is_number() && elapsed->get<double>() > 0.0)
        {
            return elapsed->get<double>();
        }
    }
    return std::nullopt;
}

/// @brief Formats the progress text shared by the status line and `[PROGRESS]` lines.
/// @param snapshot Progress to show.
/// @return `done/total node (step) | elapsed | ETA ~time`.
/// @throws None.
std::string format_progress_text(const ProgressSnapshot &snapshot)
{
    std::string text = std::to_string(snapshot.done) + "/" + std::to_string(snapshot.total);
    if (!snapshot.node_id.empty())
    {
        text += " " + snapshot.node_id;
        if (!snapshot.step.empty())
        {
            text += " (" + snapshot.step + ")";
        }
    }
    text += " | " + format_clock(snapshot.elapsed_seconds) + " | ETA ";
    text += snapshot.eta_seconds ? "~" + format_clock(*snapshot.eta_seconds) : "n/a";
    return text;
}

/// @brief Returns the width of the terminal on standard output.
/// @return Columns, or 80 when unknown.
/// @throws None.
std::size_t terminal_width()
{
    winsize size{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
    {
        return size.ws_col;
    }
    return 80;
}
} // namespace

/// @brief Stream buffer that passes text to a terminal around the status line.
class BuildProgress::LineFilter : public std::streambuf
{
public:
    /// @brief Creates a filter in front of a terminal stream buffer.
    /// @param owner Progress display that owns the status line.
    /// @param target Original stream buffer of `std::cout` or `std::cerr`.
    /// @throws None.
    LineFilter(BuildProgress &owner, std::streambuf *target)
        : owner_(&owner)
        , target_(target)
    {
    }

protected:
    /// @brief Writes one character.
    /// @param character Character, or EOF.
    /// @return The character, or a non-EOF value for EOF.
    /// @throws None.
    int_type overflow(int_type character) override
    {
        if (traits_type::eq_int_type(character, traits_type::eof()))
        {
            return traits_type::not_eof(character);
        }
        const char value = traits_type::to_char_type(character);
        owner_->write_through(target_, std::string_view(&value, 1));
        return character;
    }

    /// @brief Writes a block of characters.
    /// @param text First character.
    /// @param count Number of characters.
    /// @return @p count.
    /// @throws None.
    std::streamsize xsputn(const char *text, std::streamsize count) override
    {
        owner_->write_through(target_, std::string_view(text, static_cast<std::size_t>(count)));
        return count;
    }

    /// @brief Flushes the terminal stream buffer.
    /// @return Result of the target's sync.
    /// @throws None.
    int sync() override { return owner_->sync_through(target_); }

private:
    BuildProgress *owner_;
    std::streambuf *target_;
};

std::string format_clock(std::int64_t seconds)
{
    seconds = std::max<std::int64_t>(seconds, 0);
    const std::int64_t hours = seconds / 3600;
    std::ostringstream clock;
    if (hours > 0)
    {
        clock << hours << ':' << std::setw(2) << std::setfill('0');
    }
    clock << (seconds % 3600) / 60 << ':' << std::setw(2) << std::setfill('0') << seconds % 60;
    return clock.str();
}

std::string format_progress_line(const ProgressSnapshot &snapshot, std::size_t width)
{
    const std::size_t filled =
        snapshot.total == 0 ? 0 : std::min(kBarCells, snapshot.done * kBarCells / snapshot.total);
    std::string line = "[" + std::string(filled, '#') + std::string(kBarCells - filled, '-') +
                       "] " + format_progress_text(snapshot);
    // Stay off the last column so the terminal never wraps the line.
    const std::size_t limit = std::max<std::size_t>(width, 20) - 1;
    if (line.size() > limit)
    {
        line.resize(limit);
    }
    return line;
}

ProgressMode choose_progress_mode(bool dry_run, bool verbose, bool stdout_is_terminal)
{
    if (dry_run)
    {
        return ProgressMode::Off;
    }
    return stdout_is_terminal && !verbose ? ProgressMode::Live : ProgressMode::Lines;
}

BuildProgress::BuildProgress(const core::BuildPlan &plan, const nlohmann::json &checkpoint_packages,
                             ProgressMode mode)
    : mode_(mode)
    , total_(plan.execution_order.size())
    , calibrated_sbu_seconds_(checkpoint_sbu_seconds(checkpoint_packages))
    , run_start_(Clock::now())
    , node_start_(run_start_)
{
    for (const std::string &node_id : plan.execution_order)
    {
        const double sbu = plan.nodes.at(node_id).estimated_sbu;
        estimated_sbu_[node_id] = sbu;
        const auto state = checkpoint_packages.find(node_id);
        const bool completed = state != checkpoint_packages.end() && state->is_object() &&
                               core::json_string(*state, "status") == "completed";
        if (!completed)
        {
            pending_nodes_.insert(node_id);
            remaining_sbu_ += sbu;
        }
    }
    if (mode_ != ProgressMode::Live)
    {
        return;
    }
    terminal_ = std::cout.rdbuf();
    error_terminal_ = std::cerr.rdbuf();
    out_filter_ = std::make_unique<LineFilter>(*this, terminal_);
    error_filter_ = std::make_unique<LineFilter>(*this, error_terminal_);
    // The thread starts before the streams are redirected: if it cannot be
    // created, std::cout and std::cerr still point at their own buffers
    // instead of filters that the failed constructor frees.
    redraw_thread_ = std::jthread([this](const std::stop_token &stop) { redraw_loop(stop); });
    std::cout.rdbuf(out_filter_.get());
    std::cerr.rdbuf(error_filter_.get());
}

BuildProgress::~BuildProgress()
{
    if (mode_ != ProgressMode::Live)
    {
        return;
    }
    redraw_thread_.request_stop();
    if (redraw_thread_.joinable())
    {
        redraw_thread_.join();
    }
    const std::scoped_lock lock(mutex_);
    erase_locked();
    std::cout.rdbuf(terminal_);
    std::cerr.rdbuf(error_terminal_);
}

void BuildProgress::start_node(const std::string &node_id)
{
    {
        const std::scoped_lock lock(mutex_);
        node_id_ = node_id;
        step_.clear();
        node_skipped_ = false;
        node_start_ = Clock::now();
        if (mode_ == ProgressMode::Lines)
        {
            print_line_locked();
        }
        draw_locked();
    }
    emit_progress();
}

void BuildProgress::set_step(std::string step)
{
    {
        const std::scoped_lock lock(mutex_);
        step_ = std::move(step);
        draw_locked();
    }
    emit_progress();
}

/// @brief Writes the current progress as a `progress` event when the event stream is open.
/// @throws None.
void BuildProgress::emit_progress() const
{
    EventStream &events = EventStream::process();
    if (events.is_open())
    {
        events.progress(snapshot());
    }
}

std::optional<double> BuildProgress::seconds_per_sbu() const
{
    const std::scoped_lock lock(mutex_);
    return seconds_per_sbu_locked();
}

void BuildProgress::skip_node()
{
    const std::scoped_lock lock(mutex_);
    node_skipped_ = true;
}

void BuildProgress::finish_node()
{
    {
        const std::scoped_lock lock(mutex_);
        const double elapsed = std::chrono::duration<double>(Clock::now() - node_start_).count();
        const auto estimate = estimated_sbu_.find(node_id_);
        const double sbu = estimate == estimated_sbu_.end() ? 0.0 : estimate->second;
        if (!node_skipped_)
        {
            if (is_sbu_reference(node_id_) && elapsed > 0.0)
            {
                calibrated_sbu_seconds_ = elapsed;
            }
            if (sbu > 0.0)
            {
                measured_seconds_ += elapsed;
                measured_sbu_ += sbu;
            }
        }
        if (pending_nodes_.erase(node_id_) > 0)
        {
            remaining_sbu_ = std::max(0.0, remaining_sbu_ - sbu);
        }
        ++done_;
        node_id_.clear();
        step_.clear();
        draw_locked();
    }
    emit_progress();
}

ProgressSnapshot BuildProgress::snapshot() const
{
    const std::scoped_lock lock(mutex_);
    return snapshot_locked();
}

/// @brief Builds the snapshot; the caller holds the mutex.
/// @return Current progress with elapsed time and ETA.
/// @throws None.
ProgressSnapshot BuildProgress::snapshot_locked() const
{
    const Clock::time_point now = Clock::now();
    ProgressSnapshot snapshot{
        .done = done_,
        .total = total_,
        .node_id = node_id_,
        .step = step_,
        .elapsed_seconds =
            std::chrono::duration_cast<std::chrono::seconds>(now - run_start_).count(),
        .eta_seconds = std::nullopt};
    const std::optional<double> seconds_per_sbu = seconds_per_sbu_locked();
    if (!seconds_per_sbu)
    {
        return snapshot;
    }
    double remaining = remaining_sbu_;
    if (!node_id_.empty() && pending_nodes_.contains(node_id_))
    {
        const double current_elapsed = std::chrono::duration<double>(now - node_start_).count();
        const double current_sbu = estimated_sbu_.at(node_id_);
        remaining -= std::min(current_sbu, current_elapsed / *seconds_per_sbu);
    }
    snapshot.eta_seconds = static_cast<std::int64_t>(std::max(0.0, remaining) * *seconds_per_sbu);
    return snapshot;
}

/// @brief Returns how many seconds one SBU takes; the caller holds the mutex.
/// @return Binutils calibration, else the measured rate once enough SBU were built.
/// @throws None.
std::optional<double> BuildProgress::seconds_per_sbu_locked() const
{
    if (calibrated_sbu_seconds_)
    {
        return calibrated_sbu_seconds_;
    }
    if (measured_sbu_ >= kMinimumMeasuredSbu && measured_seconds_ > 0.0)
    {
        return measured_seconds_ / measured_sbu_;
    }
    return std::nullopt;
}

/// @brief Prints one `[PROGRESS]` line to standard output; the caller holds the mutex.
/// @throws None.
void BuildProgress::print_line_locked() const
{
    std::cout << "[PROGRESS] " << format_progress_text(snapshot_locked()) << '\n';
}

/// @brief Draws the status line at the cursor; the caller holds the mutex.
///
/// @details Does nothing outside `Live` mode or while another line is half written.
///
/// @throws None.
void BuildProgress::draw_locked()
{
    if (mode_ != ProgressMode::Live || !at_line_start_ || paused_ > 0)
    {
        return;
    }
    const std::string line =
        std::string(kClearLine) + format_progress_line(snapshot_locked(), terminal_width());
    terminal_->sputn(line.data(), static_cast<std::streamsize>(line.size()));
    terminal_->pubsync();
    line_visible_ = true;
}

/// @brief Removes the status line; the caller holds the mutex.
/// @throws None.
void BuildProgress::erase_locked()
{
    if (!line_visible_)
    {
        return;
    }
    terminal_->sputn(kClearLine.data(), static_cast<std::streamsize>(kClearLine.size()));
    terminal_->pubsync();
    line_visible_ = false;
}

/// @brief Writes program output below the status line and redraws it after a full line.
/// @param target Terminal stream buffer the text belongs to.
/// @param text Output text.
/// @throws None.
void BuildProgress::write_through(std::streambuf *target, std::string_view text)
{
    if (text.empty())
    {
        return;
    }
    const std::scoped_lock lock(mutex_);
    erase_locked();
    target->sputn(text.data(), static_cast<std::streamsize>(text.size()));
    target->pubsync();
    at_line_start_ = text.back() == '\n';
    draw_locked();
}

/// @brief Flushes a terminal stream buffer under the display's lock.
/// @param target Terminal stream buffer.
/// @return Result of its sync.
/// @throws None.
int BuildProgress::sync_through(std::streambuf *target)
{
    const std::scoped_lock lock(mutex_);
    return target->pubsync();
}

BuildProgress::Pause::Pause(BuildProgress *progress)
    : progress_(progress != nullptr && progress->mode_ == ProgressMode::Live ? progress : nullptr)
{
    if (progress_ == nullptr)
    {
        return;
    }
    const std::scoped_lock lock(progress_->mutex_);
    ++progress_->paused_;
    progress_->erase_locked();
}

BuildProgress::Pause::~Pause()
{
    if (progress_ == nullptr)
    {
        return;
    }
    const std::scoped_lock lock(progress_->mutex_);
    --progress_->paused_;
    // The command's own output may have ended mid-line; the status line
    // redraws over the current line either way (it starts with \r\033[K).
    progress_->at_line_start_ = true;
    progress_->draw_locked();
}

/// @brief Redraws the status line every second until stopped.
/// @param stop Stop token of the redraw thread.
/// @throws None.
void BuildProgress::redraw_loop(const std::stop_token &stop)
{
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested())
    {
        wake_.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
        if (!stop.stop_requested())
        {
            draw_locked();
        }
    }
}

} // namespace alfs::runner
