#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/types.h>

namespace alfs::runner
{

/// @brief Where a captured output line came from.
enum class OutputStream : std::uint8_t
{
    /// @brief The child's standard output.
    Stdout,
    /// @brief The child's standard error.
    Stderr,
    /// @brief A note of the runner itself, such as "Sent SIGINT".
    Notice
};

/// @brief One captured line, without its newline and terminal control sequences.
struct OutputLine
{
    /// @brief Origin of the line.
    OutputStream stream = OutputStream::Stdout;
    /// @brief Printable text; tabs are expanded.
    std::string text;
};

/// @brief Life-cycle state of a job.
enum class JobState : std::uint8_t
{
    /// @brief Not started yet.
    Idle,
    /// @brief The child runs.
    Running,
    /// @brief Stop was requested; the child has not ended yet.
    Stopping,
    /// @brief The child exited normally; see `JobStatus::exit_code`.
    Exited,
    /// @brief A signal ended the child; see `JobStatus::signal`.
    Signaled,
    /// @brief The program could not be started; see `JobStatus::error`.
    FailedToStart
};

/// @brief Current state and outcome of a job.
struct JobStatus
{
    /// @brief Life-cycle state.
    JobState state = JobState::Idle;
    /// @brief Exit code once `state` is `Exited`, otherwise -1.
    int exit_code = -1;
    /// @brief Ending signal once `state` is `Signaled`, otherwise 0.
    int signal = 0;
    /// @brief Why the program could not be started.
    std::string error;

    /// @brief Tells whether the job has ended (or never started because of an error).
    /// @return True for `Exited`, `Signaled`, and `FailedToStart`.
    /// @throws None.
    [[nodiscard]] bool finished() const;

    /// @brief Tells whether the job ended with exit code 0.
    /// @return True only for `Exited` with code 0.
    /// @throws None.
    [[nodiscard]] bool succeeded() const;
};

/// @brief How to run a job.
struct JobOptions
{
    /// @brief Program and arguments; the program is looked up in `PATH` when it has no slash.
    std::vector<std::string> argv;
    /// @brief Descriptor number on which the child gets the write end of the event pipe
    ///        (`alfs-builder --events fd:N`); -1 for no event pipe.
    int events_fd = -1;
    /// @brief Time between `SIGINT` and `SIGTERM` after `stop`.
    std::chrono::milliseconds stop_timeout{5000};
    /// @brief Most output lines kept; older lines are dropped first.
    std::size_t max_lines = 20000;
    /// @brief Called from the reader thread after new output, events, or a state change;
    ///        must be cheap and thread-safe (the menu posts a redraw).
    std::function<void()> on_update;
};

/// @brief Runs one child process and captures its output and event stream.
///
/// @details The child runs from an argument vector (no shell) in its own
/// process group, with standard input from `/dev/null` and standard output,
/// standard error, and (optionally) the event pipe captured by a reader
/// thread, so the caller never blocks. Every accessor is thread-safe and
/// returns copies. Destroying a running job terminates its process group.
class JobRunner
{
public:
    /// @brief Prepares a job; nothing runs until `start`.
    /// @param options Program, event descriptor, stop timeout, and update callback.
    /// @throws None.
    explicit JobRunner(JobOptions options);

    JobRunner(const JobRunner &) = delete;
    JobRunner &operator=(const JobRunner &) = delete;
    JobRunner(JobRunner &&) = delete;
    JobRunner &operator=(JobRunner &&) = delete;

    /// @brief Terminates a still running child (`SIGTERM`, then `SIGKILL`) and joins the reader.
    /// @throws None.
    ~JobRunner();

    /// @brief Starts the child and the reader thread.
    /// @throws std::logic_error If the job was already started or `argv` is empty.
    /// @throws std::runtime_error If the pipes cannot be created, `fork` fails, or the program
    ///         cannot be executed; the status is then `FailedToStart`.
    void start();

    /// @brief Asks the child to stop: `SIGINT` to its process group now, `SIGTERM` after
    ///        `JobOptions::stop_timeout`.
    /// @throws None. Does nothing unless the job is running.
    void stop();

    /// @brief Waits until the job has finished.
    /// @param timeout Longest wait.
    /// @return True when the job has finished.
    /// @throws None.
    bool wait(std::chrono::milliseconds timeout);

    /// @brief Returns the current state.
    /// @return Copy of the status.
    /// @throws None.
    [[nodiscard]] JobStatus status() const;

    /// @brief Returns the kept output lines.
    /// @return Copy of the lines, oldest first.
    /// @throws None.
    [[nodiscard]] std::vector<OutputLine> lines() const;

    /// @brief Returns how many old lines were dropped to keep at most `max_lines`.
    /// @return Dropped line count.
    /// @throws None.
    [[nodiscard]] std::size_t dropped_lines() const;

    /// @brief Returns every event received so far.
    /// @return Copy of the events in arrival order.
    /// @throws None.
    [[nodiscard]] std::vector<nlohmann::json> events() const;

    /// @brief Returns the most recent event of one type.
    /// @param type Event type such as `step`.
    /// @return The event, or nothing when none was received.
    /// @throws None.
    [[nodiscard]] std::optional<nlohmann::json> last_event(std::string_view type) const;

    /// @brief Returns the unfinished line the child is printing, such as a progress redraw.
    /// @return Printable text after the last newline (after the last `\r`); empty when none.
    /// @throws None.
    [[nodiscard]] std::string live_line() const;

    /// @brief Returns the child's process ID (also its process group ID).
    /// @return The PID, or -1 before `start`.
    /// @throws None.
    [[nodiscard]] pid_t pid() const;

private:
    /// @brief Channel index of the child's standard output.
    static constexpr std::size_t kStdoutChannel = 0;
    /// @brief Channel index of the child's standard error.
    static constexpr std::size_t kStderrChannel = 1;
    /// @brief Channel index of the event pipe.
    static constexpr std::size_t kEventsChannel = 2;
    /// @brief Number of captured channels.
    static constexpr std::size_t kChannelCount = 3;

    void spawn_child(std::array<int, 2> &out_pipe, std::array<int, 2> &err_pipe,
                     std::array<int, 2> &event_pipe);
    void signal_group(int signal_number);
    void read_loop();
    bool poll_channels(std::chrono::milliseconds timeout);
    bool read_channel(std::size_t channel);
    void feed(std::size_t channel, std::string_view data);
    void finish_line(std::size_t channel, bool end_of_line);
    void add_line(OutputStream stream, std::string text);
    void send_pending_signals();
    bool reap_child();
    void close_channels();
    void notify() const;

    JobOptions options_;
    pid_t pid_ = -1;
    std::array<int, kChannelCount> fds_ = {-1, -1, -1};
    std::array<std::string, kChannelCount> partial_;
    std::array<bool, kChannelCount> skipping_line_ = {false, false, false};
    std::array<int, 2> wake_pipe_ = {-1, -1};
    std::thread reader_;

    mutable std::mutex mutex_;
    std::condition_variable finished_cv_;
    JobStatus status_;
    std::deque<OutputLine> lines_;
    std::size_t dropped_lines_ = 0;
    std::deque<nlohmann::json> events_;
    std::string live_tail_;
    std::optional<std::chrono::steady_clock::time_point> term_deadline_;
    bool term_sent_ = false;
    int raw_wait_status_ = 0;
    bool reaped_ = false;
};

/// @brief Makes one captured line printable.
///
/// @details Removes ANSI escape sequences and control characters and expands
/// tabs to the next multiple of eight columns.
///
/// @param line Raw line without its newline.
/// @return Printable text.
/// @throws None.
[[nodiscard]] std::string sanitize_output_line(std::string_view line);

/// @brief Describes a finished or running job for a status bar.
/// @param status Job status.
/// @return `running`, `stopping`, `ok`, `failed (exit 2)`, `stopped (SIGINT)`, or the start
///         error.
/// @throws None.
[[nodiscard]] std::string describe_job_status(const JobStatus &status);

} // namespace alfs::runner
