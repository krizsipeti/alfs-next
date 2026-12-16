#include "alfs/runner/DetachedProcess.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
/// @brief Writes one value to the report pipe; a failed write leaves the parent waiting for EOF.
/// @param report Write end of the report pipe.
/// @param value Pid or errno.
/// @throws None.
void report_value(int report, int value)
{
    if (::write(report, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value)))
    {
        return; // the parent then sees a short read and reports an unknown start error
    }
}

/// @brief Prepares the detached program and executes it; called in the second child.
///
/// @details Only async-signal-safe calls. Writes its process ID to @p report, then the
/// `errno` of a failed `execvp`; a successful `execvp` closes @p report (`O_CLOEXEC`).
/// @param argv Null-terminated argument vector.
/// @param output_fd Descriptor of the output file.
/// @param report Write end of the report pipe.
/// @throws None (does not return).
[[noreturn]] void exec_detached(char *const *argv, int output_fd, int report)
{
    const pid_t self = ::getpid();
    report_value(report, self);
    const int null_fd = ::open("/dev/null", O_RDONLY);
    if (null_fd < 0 || ::dup2(null_fd, STDIN_FILENO) < 0 || ::dup2(output_fd, STDOUT_FILENO) < 0 ||
        ::dup2(output_fd, STDERR_FILENO) < 0)
    {
        const int error = errno;
        report_value(report, error);
        ::_exit(127);
    }
    // Every inherited descriptor above stderr closes at exec, however high it
    // is (RLIMIT_NOFILE may be far above 1024); report is O_CLOEXEC already,
    // so it stays open for a failed execvp and closes on success.
    if (::close_range(3, ~0U, CLOSE_RANGE_CLOEXEC) != 0)
    {
        const long limit = ::sysconf(_SC_OPEN_MAX);
        const int last = limit > 0 && limit < (1L << 20) ? static_cast<int>(limit) : 1 << 20;
        for (int descriptor = 3; descriptor < last; ++descriptor)
        {
            if (descriptor != report)
            {
                ::close(descriptor);
            }
        }
    }
    for (int signal_number = 1; signal_number < NSIG; ++signal_number)
    {
        (void)::signal(signal_number, SIG_DFL); // NOLINT(concurrency-mt-unsafe): forked child
    }
    sigset_t empty;
    sigemptyset(&empty);
    ::sigprocmask(SIG_SETMASK, &empty, nullptr); // NOLINT(concurrency-mt-unsafe): forked child
    ::execvp(argv[0], argv);
    const int error = errno;
    report_value(report, error);
    ::_exit(127);
}

/// @brief Reads exactly @p size bytes unless the pipe closes first.
/// @param descriptor Read end.
/// @param data Destination.
/// @param size Bytes wanted.
/// @return Bytes read.
/// @throws None.
std::size_t read_fully(int descriptor, void *data, std::size_t size)
{
    std::size_t done = 0;
    while (done < size)
    {
        const ssize_t count = ::read(descriptor, static_cast<char *>(data) + done, size - done);
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            break;
        }
        done += static_cast<std::size_t>(count);
    }
    return done;
}
} // namespace

pid_t start_detached(const std::vector<std::string> &argv, const std::filesystem::path &output)
{
    if (argv.empty())
    {
        throw std::runtime_error("start_detached: empty argument vector");
    }
    std::vector<std::string> arguments = argv;
    std::vector<char *> pointers;
    pointers.reserve(arguments.size() + 1);
    for (std::string &argument : arguments)
    {
        pointers.push_back(argument.data());
    }
    pointers.push_back(nullptr);
    const int output_fd = ::open(output.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (output_fd < 0)
    {
        throw std::system_error(errno, std::system_category(), "open " + output.string());
    }
    std::array<int, 2> report{};
    if (::pipe2(report.data(), O_CLOEXEC) != 0)
    {
        const int error = errno;
        ::close(output_fd);
        throw std::system_error(error, std::system_category(), "pipe2");
    }
    const pid_t first = ::fork();
    if (first == 0)
    {
        ::close(report[0]);
        const pid_t second = ::fork();
        if (second == 0)
        {
            ::setsid();
            exec_detached(pointers.data(), output_fd, report[1]);
        }
        if (second < 0)
        {
            // Pid 0 and the errno: the parent reports the real cause, not ECHILD.
            const int error = errno;
            report_value(report[1], 0);
            report_value(report[1], error);
        }
        ::_exit(0);
    }
    const int fork_error = errno;
    ::close(output_fd);
    ::close(report[1]);
    if (first < 0)
    {
        ::close(report[0]);
        throw std::system_error(fork_error, std::system_category(), "fork");
    }
    int status = 0;
    while (::waitpid(first, &status, 0) < 0 && errno == EINTR)
    {
    }
    pid_t pid = 0;
    int exec_error = 0;
    const bool got_pid = read_fully(report[0], &pid, sizeof(pid)) == sizeof(pid);
    const bool failed =
        read_fully(report[0], &exec_error, sizeof(exec_error)) == sizeof(exec_error);
    ::close(report[0]);
    if (!got_pid || failed)
    {
        throw std::system_error(failed ? exec_error : ECHILD, std::system_category(),
                                "cannot start " + argv.front());
    }
    return pid;
}

bool process_alive(pid_t pid)
{
    return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM);
}

} // namespace alfs::runner
