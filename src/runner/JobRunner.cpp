#include "alfs/runner/JobRunner.hpp"

#include "alfs/core/ChildDescriptors.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/runner/EventStream.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <ranges>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
/// @brief Poll interval of the reader thread; also the stop-timeout resolution.
constexpr std::chrono::milliseconds kPollInterval{100};
/// @brief How long output is still read after the child exited (grandchildren may hold pipes).
constexpr std::chrono::milliseconds kDrainAfterExit{500};
/// @brief How long the destructor waits after `SIGTERM` before `SIGKILL`.
constexpr std::chrono::milliseconds kDestructorGrace{2000};
/// @brief Bytes read from a pipe at once.
constexpr std::size_t kReadChunk = 65536;
/// @brief Most events kept per job.
constexpr std::size_t kMaxEvents = 100000;
/// @brief Longest output line kept whole; a longer one is split.
constexpr std::size_t kMaxLineBytes = std::size_t{64} * 1024;
/// @brief Longest event line; a longer one is dropped (a cut JSON line is useless).
constexpr std::size_t kMaxEventBytes = std::size_t{1024} * 1024;

/// @brief Closes a descriptor if it is open and marks it closed.
/// @param fd Descriptor; set to -1.
/// @throws None.
void close_fd(int &fd)
{
    if (fd >= 0)
    {
        ::close(fd);
        fd = -1;
    }
}

/// @brief Creates a close-on-exec pipe.
/// @return Read and write ends.
/// @throws std::runtime_error If the pipe cannot be created.
std::array<int, 2> make_pipe()
{
    std::array<int, 2> ends = {-1, -1};
    if (::pipe2(ends.data(), O_CLOEXEC) != 0)
    {
        throw std::runtime_error(std::string("cannot create a pipe: ") +
                                 std::system_category().message(errno));
    }
    return ends;
}

/// @brief Makes a descriptor non-blocking.
/// @param fd Descriptor.
/// @throws None.
void set_nonblocking(int fd)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/// @brief Sets up the forked child and executes the program; never returns.
///
/// @details Only async-signal-safe calls: a new process group, default signal
/// dispositions and an empty mask (the menu ignores or catches some), the
/// standard descriptors, and the event descriptor. An exec failure writes
/// `errno` to @p error_fd.
///
/// @param argv Null-terminated argument vector.
/// @param stdio Descriptors for standard input, output, and error.
/// @param event_fd Write end of the event pipe, or -1.
/// @param event_target Descriptor number the event pipe must get.
/// @param error_fd Close-on-exec pipe that reports an exec failure.
/// @throws None.
[[noreturn]] void exec_child(const std::vector<char *> &argv, const std::array<int, 3> &stdio,
                             int event_fd, int event_target, int error_fd)
{
    ::setpgid(0, 0);
    sigset_t empty;
    sigemptyset(&empty);
    pthread_sigmask(SIG_SETMASK, &empty, nullptr);
    struct sigaction default_action = {};
    default_action.sa_handler = SIG_DFL; // NOLINT(cppcoreguidelines-pro-type-union-access)
    for (const int signal_number :
         {SIGINT, SIGTERM, SIGQUIT, SIGHUP, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU, SIGCHLD, SIGWINCH})
    {
        ::sigaction(signal_number, &default_action, nullptr);
    }
    if (event_fd >= 0 && error_fd == event_target)
    {
        // The event descriptor number is taken by the error pipe: move that away first.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
        error_fd = ::fcntl(error_fd, F_DUPFD_CLOEXEC, event_target + 1);
    }
    for (int target = 0; target < 3; ++target)
    {
        ::dup2(stdio.at(static_cast<std::size_t>(target)), target);
    }
    // Nothing else the menu holds (another thread's files, pipes of other
    // jobs) may reach the program; the error pipe stays usable until exec.
    alfs::core::close_descriptors_on_exec_from(3);
    if (event_fd >= 0)
    {
        if (event_fd == event_target)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
            ::fcntl(event_fd, F_SETFD, 0);
        }
        else
        {
            ::dup2(event_fd, event_target);
        }
    }
    ::execvp(argv.front(), argv.data());
    const int error = errno;
    [[maybe_unused]] const ssize_t written = ::write(error_fd, &error, sizeof error);
    ::_exit(127);
}

/// @brief Names a signal for status texts.
/// @param signal_number Signal number.
/// @return `SIGINT`, `SIGTERM`, `SIGKILL`, or `signal N`.
/// @throws None.
std::string signal_name(int signal_number)
{
    switch (signal_number)
    {
    case SIGINT:
        return "SIGINT";
    case SIGTERM:
        return "SIGTERM";
    case SIGKILL:
        return "SIGKILL";
    default:
        return "signal " + std::to_string(signal_number);
    }
}

/// @brief Skips one ANSI escape sequence.
/// @param line Text being sanitized.
/// @param index Position of the ESC character.
/// @return Position after the sequence.
/// @throws None.
std::size_t skip_escape_sequence(std::string_view line, std::size_t index)
{
    ++index;
    if (index < line.size() && line[index] == '[')
    {
        ++index;
        while (index < line.size() && (line[index] < 0x40 || line[index] > 0x7e))
        {
            ++index;
        }
    }
    return index + 1;
}
} // namespace

bool JobStatus::finished() const
{
    return state == JobState::Exited || state == JobState::Signaled ||
           state == JobState::FailedToStart;
}

bool JobStatus::succeeded() const
{
    return state == JobState::Exited && exit_code == 0;
}

JobRunner::JobRunner(JobOptions options)
    : options_(std::move(options))
{
}

JobRunner::~JobRunner()
{
    if (reader_.joinable())
    {
        if (!wait(std::chrono::milliseconds(0)))
        {
            signal_group(SIGTERM);
            if (!wait(kDestructorGrace))
            {
                signal_group(SIGKILL);
            }
        }
        reader_.join();
    }
    close_channels();
    close_fd(wake_pipe_[0]);
    close_fd(wake_pipe_[1]);
}

void JobRunner::start()
{
    if (pid_ >= 0 || options_.argv.empty())
    {
        throw std::logic_error("JobRunner::start: already started or no program");
    }
    std::array<int, 2> out_pipe = {-1, -1};
    std::array<int, 2> err_pipe = {-1, -1};
    std::array<int, 2> event_pipe = {-1, -1};
    try
    {
        out_pipe = make_pipe();
        err_pipe = make_pipe();
        if (options_.events_fd >= 0)
        {
            event_pipe = make_pipe();
        }
        wake_pipe_ = make_pipe();
        spawn_child(out_pipe, err_pipe, event_pipe);
    }
    catch (...)
    {
        // Whatever was opened before the failure (spawn_child closes what it handled).
        for (std::array<int, 2> *pipe : {&out_pipe, &err_pipe, &event_pipe, &wake_pipe_})
        {
            close_fd((*pipe)[0]);
            close_fd((*pipe)[1]);
        }
        throw;
    }
    fds_ = {out_pipe[0], err_pipe[0], event_pipe[0]};
    for (const int fd : fds_)
    {
        if (fd >= 0)
        {
            set_nonblocking(fd);
        }
    }
    set_nonblocking(wake_pipe_[0]);
    {
        const std::scoped_lock lock(mutex_);
        status_.state = JobState::Running;
    }
    try
    {
        reader_ = std::thread([this] { read_loop(); });
    }
    catch (...)
    {
        // No reader: stop and reap the child here rather than leave it running.
        ::kill(-pid_, SIGKILL);
        while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR)
        {
        }
        close_channels();
        close_fd(wake_pipe_[0]);
        close_fd(wake_pipe_[1]);
        const std::scoped_lock lock(mutex_);
        reaped_ = true;
        status_.state = JobState::FailedToStart;
        status_.error = "cannot start the output reader";
        throw;
    }
}

/// @brief Forks and executes the child, then closes the child's pipe ends here.
///
/// @param out_pipe Standard output pipe; its write end is closed (-1) on return, and its
///        read end too when the child cannot be started.
/// @param err_pipe Standard error pipe; handled like @p out_pipe.
/// @param event_pipe Event pipe or `{-1, -1}`; handled like @p out_pipe.
/// @throws std::runtime_error If `fork` fails or the program cannot be executed.
void JobRunner::spawn_child(std::array<int, 2> &out_pipe, std::array<int, 2> &err_pipe,
                            std::array<int, 2> &event_pipe)
{
    std::vector<char *> argv;
    argv.reserve(options_.argv.size() + 1);
    for (std::string &argument : options_.argv)
    {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    std::array<int, 2> error_pipe = make_pipe();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open.
    int null_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    std::string error;
    pid_t child = -1;
    if (null_fd < 0)
    {
        error = std::string("cannot open /dev/null: ") + std::system_category().message(errno);
    }
    else
    {
        child = ::fork();
        if (child == 0)
        {
            exec_child(argv, {null_fd, out_pipe[1], err_pipe[1]}, event_pipe[1], options_.events_fd,
                       error_pipe[1]);
        }
        if (child < 0)
        {
            error = std::string("cannot fork: ") + std::system_category().message(errno);
        }
    }
    close_fd(null_fd);
    close_fd(out_pipe[1]);
    close_fd(err_pipe[1]);
    close_fd(event_pipe[1]);
    close_fd(error_pipe[1]);
    if (child > 0)
    {
        int exec_error = 0;
        ssize_t count = 0;
        do
        {
            count = ::read(error_pipe[0], &exec_error, sizeof exec_error);
        } while (count < 0 && errno == EINTR);
        if (std::cmp_equal(count, sizeof exec_error))
        {
            while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR)
            {
            }
            error = "cannot run " + options_.argv.front() + ": " +
                    std::system_category().message(exec_error);
        }
    }
    close_fd(error_pipe[0]);
    if (!error.empty())
    {
        close_fd(out_pipe[0]);
        close_fd(err_pipe[0]);
        close_fd(event_pipe[0]);
        const std::scoped_lock lock(mutex_);
        status_.state = JobState::FailedToStart;
        status_.error = error;
        throw std::runtime_error(error);
    }
    ::setpgid(child, child); // the child does the same; whichever runs first wins
    pid_ = child;
}

/// @brief Signals the child's process group unless the child was already reaped.
///
/// @details Holding the mutex across the check and kill() keeps reap_child()
/// from reaping in between; once reaped, the process group ID may belong to
/// an unrelated process.
/// @param signal_number Signal to send.
/// @throws None.
void JobRunner::signal_group(int signal_number)
{
    const std::scoped_lock lock(mutex_);
    if (pid_ > 0 && !reaped_)
    {
        ::kill(-pid_, signal_number);
    }
}

void JobRunner::stop()
{
    {
        const std::scoped_lock lock(mutex_);
        if (status_.state != JobState::Running)
        {
            return;
        }
        status_.state = JobState::Stopping;
        term_deadline_ = std::chrono::steady_clock::now() + options_.stop_timeout;
    }
    signal_group(SIGINT);
    add_line(OutputStream::Notice, "Sent SIGINT to process group " + std::to_string(pid_));
    const char wake = 1;
    [[maybe_unused]] const ssize_t written = ::write(wake_pipe_[1], &wake, 1);
    notify();
}

bool JobRunner::wait(std::chrono::milliseconds timeout)
{
    std::unique_lock lock(mutex_);
    return finished_cv_.wait_for(lock, timeout, [this] { return status_.finished(); });
}

JobStatus JobRunner::status() const
{
    const std::scoped_lock lock(mutex_);
    return status_;
}

std::vector<OutputLine> JobRunner::lines() const
{
    const std::scoped_lock lock(mutex_);
    return {lines_.begin(), lines_.end()};
}

std::size_t JobRunner::dropped_lines() const
{
    const std::scoped_lock lock(mutex_);
    return dropped_lines_;
}

std::vector<nlohmann::json> JobRunner::events() const
{
    const std::scoped_lock lock(mutex_);
    return {events_.begin(), events_.end()};
}

std::optional<nlohmann::json> JobRunner::last_event(std::string_view type) const
{
    const std::scoped_lock lock(mutex_);
    for (const nlohmann::json &event : std::views::reverse(events_))
    {
        if (core::json_string(event, "event") == type)
        {
            return event;
        }
    }
    return std::nullopt;
}

std::string JobRunner::live_line() const
{
    const std::scoped_lock lock(mutex_);
    return live_tail_;
}

pid_t JobRunner::pid() const
{
    return pid_;
}

/// @brief Reader thread: reads every channel until the child ended and the pipes are drained,
///        then records the final status.
/// @throws None.
void JobRunner::read_loop()
{
    std::optional<std::chrono::steady_clock::time_point> exited_at;
    while (true)
    {
        const bool any_open =
            fds_[kStdoutChannel] >= 0 || fds_[kStderrChannel] >= 0 || fds_[kEventsChannel] >= 0;
        if (!any_open && exited_at)
        {
            break;
        }
        if (poll_channels(kPollInterval))
        {
            notify();
        }
        send_pending_signals();
        if (!exited_at && reap_child())
        {
            exited_at = std::chrono::steady_clock::now();
        }
        if (exited_at && std::chrono::steady_clock::now() - *exited_at > kDrainAfterExit)
        {
            close_channels(); // a grandchild still holds a pipe open
        }
    }
    for (std::size_t channel = 0; channel < kChannelCount; ++channel)
    {
        finish_line(channel, false);
    }
    {
        const std::scoped_lock lock(mutex_);
        if (WIFEXITED(raw_wait_status_))
        {
            status_.state = JobState::Exited;
            status_.exit_code = WEXITSTATUS(raw_wait_status_);
        }
        else
        {
            status_.state = JobState::Signaled;
            status_.signal = WTERMSIG(raw_wait_status_);
        }
    }
    add_line(OutputStream::Notice, "Finished: " + describe_job_status(status()));
    finished_cv_.notify_all();
    notify();
}

/// @brief Waits for data on the open channels and reads what arrived.
/// @param timeout Longest wait.
/// @return True when output or events were read.
/// @throws None.
bool JobRunner::poll_channels(std::chrono::milliseconds timeout)
{
    std::array<pollfd, kChannelCount + 1> polled{};
    std::array<std::size_t, kChannelCount + 1> channels{};
    nfds_t count = 0;
    for (std::size_t channel = 0; channel < kChannelCount; ++channel)
    {
        if (fds_.at(channel) >= 0)
        {
            polled.at(count) = {.fd = fds_.at(channel), .events = POLLIN, .revents = 0};
            channels.at(count++) = channel;
        }
    }
    polled.at(count) = {.fd = wake_pipe_[0], .events = POLLIN, .revents = 0};
    channels.at(count++) = kChannelCount;
    if (::poll(polled.data(), count, static_cast<int>(timeout.count())) <= 0)
    {
        return false;
    }
    bool changed = false;
    for (nfds_t index = 0; index < count; ++index)
    {
        if ((polled.at(index).revents & (POLLIN | POLLHUP | POLLERR)) == 0)
        {
            continue;
        }
        if (channels.at(index) == kChannelCount)
        {
            std::array<char, 64> drained{};
            while (::read(wake_pipe_[0], drained.data(), drained.size()) > 0)
            {
            }
            continue;
        }
        changed = read_channel(channels.at(index)) || changed;
    }
    return changed;
}

/// @brief Reads what is available on one channel; closes it at end of file.
/// @param channel Channel index.
/// @return True when data was read.
/// @throws None.
bool JobRunner::read_channel(std::size_t channel)
{
    std::string buffer(kReadChunk, '\0');
    const ssize_t count = ::read(fds_.at(channel), buffer.data(), buffer.size());
    if (count > 0)
    {
        feed(channel, std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        return true;
    }
    if (count == 0 || (errno != EAGAIN && errno != EINTR))
    {
        close_fd(fds_.at(channel));
        finish_line(channel, false);
    }
    return false;
}

/// @brief Splits a chunk into lines: `\n` ends a line, a lone `\r` discards the line so far.
/// @param channel Channel index.
/// @param data Bytes read.
/// @throws None.
void JobRunner::feed(std::size_t channel, std::string_view data)
{
    std::string &partial = partial_.at(channel);
    for (const char character : data)
    {
        if (character == '\n')
        {
            if (skipping_line_.at(channel))
            {
                skipping_line_.at(channel) = false; // the end of an oversized event line
                partial.clear();
                continue;
            }
            if (!partial.empty() && partial.back() == '\r')
            {
                partial.pop_back();
            }
            finish_line(channel, true);
        }
        else if (skipping_line_.at(channel))
        {
            continue;
        }
        else if (channel == kEventsChannel && partial.size() >= kMaxEventBytes)
        {
            partial.clear(); // drop the event: a cut JSON line cannot be parsed
            skipping_line_.at(channel) = true;
        }
        else if (channel != kEventsChannel && partial.size() >= kMaxLineBytes)
        {
            finish_line(channel, true); // a child that never prints a newline
            partial += character;
        }
        else if (!partial.empty() && partial.back() == '\r')
        {
            partial.assign(1, character); // a progress redraw replaces the line
        }
        else
        {
            partial += character;
        }
    }
    if (channel != kEventsChannel)
    {
        std::string tail = sanitize_output_line(partial);
        const std::scoped_lock lock(mutex_);
        live_tail_ = std::move(tail);
    }
}

/// @brief Stores the pending line of a channel, as an event or as output.
/// @param channel Channel index.
/// @param end_of_line True for a newline (an empty line is kept); false at end of file.
/// @throws None.
void JobRunner::finish_line(std::size_t channel, bool end_of_line)
{
    std::string &partial = partial_.at(channel);
    if (channel == kEventsChannel)
    {
        if (std::optional<nlohmann::json> event = parse_event_line(partial))
        {
            const std::scoped_lock lock(mutex_);
            if (events_.size() >= kMaxEvents)
            {
                events_.pop_front();
            }
            events_.push_back(std::move(*event));
        }
    }
    else if (end_of_line || !partial.empty())
    {
        add_line(channel == kStderrChannel ? OutputStream::Stderr : OutputStream::Stdout,
                 sanitize_output_line(partial));
        const std::scoped_lock lock(mutex_);
        live_tail_.clear();
    }
    partial.clear();
}

/// @brief Appends a line, dropping the oldest beyond `max_lines`.
/// @param stream Origin.
/// @param text Printable text.
/// @throws None.
void JobRunner::add_line(OutputStream stream, std::string text)
{
    const std::scoped_lock lock(mutex_);
    lines_.push_back({stream, std::move(text)});
    while (lines_.size() > std::max<std::size_t>(options_.max_lines, 1))
    {
        lines_.pop_front();
        ++dropped_lines_;
    }
}

/// @brief Sends `SIGTERM` once the stop timeout has passed.
/// @throws None.
void JobRunner::send_pending_signals()
{
    {
        const std::scoped_lock lock(mutex_);
        if (term_sent_ || !term_deadline_ || std::chrono::steady_clock::now() < *term_deadline_)
        {
            return;
        }
        term_sent_ = true;
    }
    signal_group(SIGTERM);
    add_line(OutputStream::Notice, "Still running; sent SIGTERM");
    notify();
}

/// @brief Collects the child's exit status without waiting.
/// @return True when the child has ended.
/// @throws None.
bool JobRunner::reap_child()
{
    // Under the mutex, so signal_group() never signals a reaped (reusable) process group.
    const std::scoped_lock lock(mutex_);
    int wait_status = 0;
    pid_t reaped = ::waitpid(pid_, &wait_status, WNOHANG);
    while (reaped < 0 && errno == EINTR)
    {
        reaped = ::waitpid(pid_, &wait_status, WNOHANG);
    }
    if (reaped != pid_)
    {
        return false;
    }
    reaped_ = true;
    raw_wait_status_ = wait_status;
    return true;
}

/// @brief Closes every captured channel.
/// @throws None.
void JobRunner::close_channels()
{
    for (int &fd : fds_)
    {
        close_fd(fd);
    }
}

/// @brief Calls the update callback, if any.
/// @throws None.
void JobRunner::notify() const
{
    if (options_.on_update)
    {
        options_.on_update();
    }
}

std::string sanitize_output_line(std::string_view line)
{
    constexpr std::size_t kTabWidth = 8;
    std::string text;
    std::size_t index = 0;
    while (index < line.size())
    {
        const char character = line[index];
        if (character == '\x1b')
        {
            index = skip_escape_sequence(line, index);
            continue;
        }
        if (character == '\t')
        {
            text.append(kTabWidth - (text.size() % kTabWidth), ' ');
        }
        else if (static_cast<unsigned char>(character) >= 0x20 && character != 0x7f)
        {
            text += character;
        }
        ++index;
    }
    return text;
}

std::string describe_job_status(const JobStatus &status)
{
    switch (status.state)
    {
    case JobState::Idle:
        return "not started";
    case JobState::Running:
        return "running";
    case JobState::Stopping:
        return "stopping";
    case JobState::Exited:
        return status.exit_code == 0 ? "ok"
                                     : "failed (exit " + std::to_string(status.exit_code) + ")";
    case JobState::Signaled:
        return "stopped (" + signal_name(status.signal) + ")";
    default:
        return status.error.empty() ? "failed to start" : status.error;
    }
}

} // namespace alfs::runner
