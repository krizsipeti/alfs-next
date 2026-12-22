#include "alfs/core/ChildDescriptors.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "NamespaceJailDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Writes a complete buffer to a file descriptor.
///
/// @param descriptor Open file descriptor receiving the bytes.
/// @param buffer Data to write.
/// @param size Number of bytes to write.
/// @throws std::runtime_error If writing fails.
void write_all(int descriptor, const char *buffer, size_t size)
{
    size_t written = 0;
    while (written < size)
    {
        const ssize_t count = ::write(descriptor, buffer + written, size - written);
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("Unable to write captured build output.");
        }
        written += static_cast<size_t>(count);
    }
}

/// @brief Sets up the forked child's standard descriptors and runs the reaping launcher.
///
/// @details Standard input is /dev/null, output goes to the package log (or the pipe of a
/// verbose run), the umask is 022, and only the standard descriptors stay open. Runs in the
/// forked child: only async-signal-safe calls.
///
/// @param argv Null-terminated bwrap argument vector, built before the fork.
/// @param parent_pid Process ID of alfs-next, taken before the fork.
/// @param persona Personality of bwrap and the sandbox's programs.
/// @param sockets Abstract socket scope of the sandbox, chosen before the fork.
/// @param log_descriptor Package log, or -1 without one.
/// @param output_pipe Read and write ends of a verbose run's output pipe.
/// @param verbose Whether output goes to the pipe instead of the log.
/// @throws None (does not return).
[[noreturn]] void exec_sandbox(char *const *argv, pid_t parent_pid,
                               detail::SandboxPersonality persona,
                               detail::AbstractSocketScope sockets, int log_descriptor,
                               const std::array<int, 2> &output_pipe, bool verbose)
{
    // Book commands run unattended: a prompt or `read` must see EOF instead of
    // waiting on the terminal of alfs-builder. Heredocs still supply their own stdin.
    const int null_descriptor = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_descriptor < 0 || dup2(null_descriptor, STDIN_FILENO) < 0)
        _exit(126);
    if (null_descriptor != STDIN_FILENO)
        ::close(null_descriptor);
    if (log_descriptor >= 0)
    {
        if (verbose)
        {
            ::close(output_pipe[0]);
            if (dup2(output_pipe[1], STDOUT_FILENO) < 0 || dup2(output_pipe[1], STDERR_FILENO) < 0)
                _exit(126);
            ::close(output_pipe[1]);
        }
        else if (dup2(log_descriptor, STDOUT_FILENO) < 0 || dup2(log_descriptor, STDERR_FILENO) < 0)
        {
            _exit(126);
        }
        ::close(log_descriptor);
    }
    // Book commands expect umask 022, which LFS sets for the lfs user. A
    // host login umask of 002 (Ubuntu, Fedora) would otherwise leave
    // /etc/passwd, /usr/bin programs and /boot group-writable.
    (void)::umask(S_IWGRP | S_IWOTH);
    // bwrap hands every open descriptor on into the sandbox, and the
    // launcher below stays alive for the whole build: keep nothing but
    // the standard three, whatever another thread opened meanwhile.
    core::close_descriptors_from(3);
    detail::reset_signals_for_sandbox();
    detail::run_reaping_sandbox(argv, parent_pid, persona, sockets);
}

/// @brief Copies a verbose run's output to the package log and the terminal until the sandbox
///        closes the pipe, then closes the pipe and the log.
///
/// @details A stop request ends the sandbox on every pass (terminate_sandbox_on_stop()). A
/// failure is kept for the caller, who still waits for the sandbox.
///
/// @param pid Sandbox launcher process.
/// @param log_descriptor Package log.
/// @param output_pipe Read and write ends of the output pipe; the write end is closed first.
/// @param stop_sent When the sandbox was last told to stop, if it was.
/// @param capture_failure Receives the first read or write failure.
/// @throws std::bad_alloc If a failure cannot be recorded.
void capture_output(pid_t pid, int log_descriptor, const std::array<int, 2> &output_pipe,
                    std::optional<std::chrono::steady_clock::time_point> &stop_sent,
                    std::exception_ptr &capture_failure)
{
    ::close(output_pipe[1]);
    std::array<char, 4096> buffer{};
    while (true)
    {
        // Checked on every pass: a command that prints without pause
        // keeps poll() ready and must still see a stop request.
        detail::terminate_sandbox_on_stop(pid, stop_sent);
        // poll() is never restarted by SA_RESTART, so a stop request is seen here.
        pollfd readable{.fd = output_pipe[0], .events = POLLIN, .revents = 0};
        const int ready = ::poll(&readable, 1, 200);
        if (ready <= 0)
        {
            if (ready < 0 && errno != EINTR)
            {
                capture_failure = std::make_exception_ptr(
                    std::runtime_error("Unable to capture build command output."));
                break;
            }
            continue;
        }
        const ssize_t count = ::read(output_pipe[0], buffer.data(), buffer.size());
        if (count == 0)
            break;
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            capture_failure = std::make_exception_ptr(
                std::runtime_error("Unable to capture build command output."));
            break;
        }
        const auto byte_count = static_cast<size_t>(count);
        if (!capture_failure)
        {
            try
            {
                write_all(log_descriptor, buffer.data(), byte_count);
                write_all(STDOUT_FILENO, buffer.data(), byte_count);
            }
            catch (...)
            {
                capture_failure = std::current_exception();
            }
        }
    }
    ::close(output_pipe[0]);
    ::close(log_descriptor);
}
} // namespace

namespace detail
{
int run_sandbox(std::vector<std::string> &args, const std::filesystem::path &log_file, bool verbose,
                SandboxPersonality persona, bool network, std::int64_t &peak_rss_kb)
{
    int log_descriptor = -1;
    std::array<int, 2> output_pipe{-1, -1};
    if (!log_file.empty())
    {
        log_descriptor =
            ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (log_descriptor < 0)
            throw std::runtime_error("Unable to open package log " + log_file.string() + ".");
        if (verbose && pipe2(output_pipe.data(), O_CLOEXEC) != 0)
        {
            ::close(log_descriptor);
            throw std::runtime_error("Unable to create build output pipe.");
        }
    }

    // Built before fork(): the child may only make async-signal-safe calls,
    // and another thread (the progress display) may hold the allocator lock.
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (auto &arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);

    // The host's network namespace holds its abstract UNIX sockets too.
    const detail::AbstractSocketScope sockets = detail::abstract_socket_scope(network);
    const pid_t parent_pid = ::getpid();
    const pid_t pid = fork();
    if (pid < 0)
    {
        if (log_descriptor >= 0)
            ::close(log_descriptor);
        if (output_pipe[0] >= 0)
        {
            ::close(output_pipe[0]);
            ::close(output_pipe[1]);
        }
        throw std::runtime_error("fork() failed in build sandbox");
    }
    if (pid == 0)
        exec_sandbox(argv.data(), parent_pid, persona, sockets, log_descriptor, output_pipe,
                     verbose);
    if (log_descriptor >= 0 && !verbose)
        ::close(log_descriptor);
    std::exception_ptr capture_failure;
    std::optional<std::chrono::steady_clock::time_point> stop_sent;
    if (verbose && output_pipe[1] >= 0)
        capture_output(pid, log_descriptor, output_pipe, stop_sent, capture_failure);
    const int status = detail::wait_for_sandbox(pid, peak_rss_kb, stop_sent);
    if (capture_failure)
        std::rethrow_exception(capture_failure);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
} // namespace detail
} // namespace alfs::runner
