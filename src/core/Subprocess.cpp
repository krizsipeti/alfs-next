#include "alfs/core/Subprocess.hpp"

#include "alfs/core/ChildDescriptors.hpp"
#include "alfs/core/ErrnoText.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ; // NOLINT(readability-redundant-declaration): POSIX global

namespace alfs::core
{
namespace
{
/// @brief Owns the spawn attributes and file actions for one child.
class SpawnSetup
{
public:
    /// @brief Initializes both objects.
    /// @throws std::runtime_error If either cannot be initialized.
    SpawnSetup()
    {
        if (::posix_spawn_file_actions_init(&actions_) != 0)
            throw std::runtime_error("Unable to prepare a child process.");
        if (::posix_spawnattr_init(&attributes_) != 0)
        {
            ::posix_spawn_file_actions_destroy(&actions_);
            throw std::runtime_error("Unable to prepare a child process.");
        }
    }
    SpawnSetup(const SpawnSetup &) = delete;
    SpawnSetup &operator=(const SpawnSetup &) = delete;
    SpawnSetup(SpawnSetup &&) = delete;
    SpawnSetup &operator=(SpawnSetup &&) = delete;

    /// @brief Releases both objects.
    /// @throws None.
    ~SpawnSetup()
    {
        ::posix_spawnattr_destroy(&attributes_);
        ::posix_spawn_file_actions_destroy(&actions_);
    }

    /// @brief File actions (dup2, open, chdir) run in the child.
    /// @return The actions.
    /// @throws None.
    posix_spawn_file_actions_t *actions() { return &actions_; }

    /// @brief Signal and flag attributes of the child.
    /// @return The attributes.
    /// @throws None.
    posix_spawnattr_t *attributes() { return &attributes_; }

private:
    posix_spawn_file_actions_t actions_{};
    posix_spawnattr_t attributes_{};
};

/// @brief Closes a descriptor once and forgets it.
/// @param descriptor Descriptor to close; set to -1.
/// @throws None.
void close_descriptor(int &descriptor)
{
    if (descriptor >= 0)
        ::close(descriptor);
    descriptor = -1;
}

/// @brief Keeps a timed command's process group from outliving the caller.
///
/// @details A timed command runs in its own process group, so the terminal's
/// Ctrl+C and the menu's job cancellation, which signal the caller's group,
/// do not reach it. The guard is a forked copy of the caller that leads that
/// group and blocks reading one end of a socket pair. When the caller ends,
/// however it ends (a signal, SIGKILL, a crash), its end closes, the read
/// returns, and the guard kills the whole group. A caller that finishes
/// normally sends a byte first, and the guard exits leaving the group alone.
/// The guard exists before the command is started, so there is no moment
/// when the command could be orphaned unguarded.
class GroupGuard
{
public:
    /// @brief Forks the guard as the leader of a new process group.
    /// @throws std::runtime_error If the socket pair or the guard cannot be created.
    GroupGuard()
    {
        std::array<int, 2> ends{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()) != 0)
            throw std::runtime_error(std::string("Unable to create a socket pair: ") +
                                     errno_text(errno));
        // No handler of the caller may run in the guard: it starts with every
        // signal blocked (SIGKILL cannot be), and the caller's mask comes back.
        sigset_t all_signals;
        sigset_t previous;
        ::sigfillset(&all_signals);
        ::pthread_sigmask(SIG_SETMASK, &all_signals, &previous);
        const pid_t guard = ::fork();
        if (guard == 0)
            watch(ends[0]); // never returns
        const int fork_error = errno;
        ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
        ::close(ends[0]);
        if (guard < 0)
        {
            ::close(ends[1]);
            throw std::runtime_error(std::string("Unable to start a process group guard: ") +
                                     errno_text(fork_error));
        }
        // Both sides set the group, so it exists whichever runs first.
        (void)::setpgid(guard, guard);
        pid_ = guard;
        release_ = ends[1];
    }
    GroupGuard(const GroupGuard &) = delete;
    GroupGuard &operator=(const GroupGuard &) = delete;
    GroupGuard(GroupGuard &&) = delete;
    GroupGuard &operator=(GroupGuard &&) = delete;

    /// @brief Releases the guard (the group stays) and reaps it.
    /// @throws None.
    ~GroupGuard()
    {
        // MSG_NOSIGNAL: a guard killed with its group must not raise SIGPIPE here.
        const char done = 0;
        (void)::send(release_, &done, 1, MSG_NOSIGNAL);
        ::close(release_);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR)
        {
        }
    }

    /// @brief Process group the command joins; the guard's own pid.
    /// @return Group id.
    /// @throws None.
    [[nodiscard]] pid_t group() const noexcept { return pid_; }

private:
    /// @brief Runs in the guard: waits for the release byte or the caller's end.
    ///
    /// @details Async-signal-safe calls only: the caller may have other threads.
    ///
    /// @param watched Guard's end of the socket pair.
    /// @throws None; it never returns.
    [[noreturn]] static void watch(int watched) noexcept
    {
        if (::setpgid(0, 0) != 0 && ::getpgrp() != ::getpid())
            ::_exit(1);
        // Hold nothing of the caller's open: not its output pipes, not the other end.
        const int null_device = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null_device >= 0)
        {
            (void)::dup2(null_device, STDIN_FILENO);
            (void)::dup2(null_device, STDOUT_FILENO);
            (void)::dup2(null_device, STDERR_FILENO);
        }
        if (::dup2(watched, 3) != 3)
            ::_exit(1);
        close_descriptors_from(4);
        char byte = 0;
        ssize_t count = 0;
        do
        {
            count = ::read(3, &byte, 1);
        } while (count < 0 && errno == EINTR);
        // The caller is gone: take the whole group with it. Never the
        // caller's own group, should this process not lead a new one.
        if (count != 1 && ::getpgrp() == ::getpid())
            ::kill(0, SIGKILL);
        ::_exit(0);
    }

    pid_t pid_ = -1;
    int release_ = -1;
};

/// @brief Builds the child's environment: the parent's with the overrides applied.
/// @param overrides `NAME=value` entries.
/// @return Entries in environ order, overrides replacing equal names.
/// @throws None.
std::vector<std::string> child_environment(const std::vector<std::string> &overrides)
{
    std::vector<std::string> entries;
    const auto name_of = [](std::string_view entry)
    {
        return entry.substr(0, entry.find('='));
    };
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry)
    {
        const std::string_view current(*entry);
        bool replaced = false;
        for (const std::string &override_entry : overrides)
            replaced = replaced || name_of(override_entry) == name_of(current);
        if (!replaced)
            entries.emplace_back(current);
    }
    entries.insert(entries.end(), overrides.begin(), overrides.end());
    return entries;
}

/// @brief Builds the child's argument and environment vectors.
/// @param request Program, arguments, and environment overrides.
/// @param argv Receives pointers into the request's arguments, ending with a null pointer.
/// @param environment_entries Receives the child's environment when the request overrides
///        any of it; must outlive @p envp.
/// @param envp Receives pointers into @p environment_entries, ending with a null pointer;
///        stays empty when the child gets the parent's environment.
/// @throws std::bad_alloc If the vectors cannot be allocated.
void build_child_vectors(const SubprocessRequest &request, std::vector<char *> &argv,
                         std::vector<std::string> &environment_entries, std::vector<char *> &envp)
{
    argv.reserve(request.argv.size() + 1);
    for (const std::string &argument : request.argv)
        argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);
    if (!request.environment.empty())
    {
        environment_entries = child_environment(request.environment);
        envp.reserve(environment_entries.size() + 1);
        for (std::string &entry : environment_entries)
            envp.push_back(entry.data());
        envp.push_back(nullptr);
    }
}

/// @brief Adds the child's file actions: its standard streams, the closing of every
/// inherited descriptor above them, and its working directory.
/// @param request Streams and working directory.
/// @param capture Whether the output goes into the capture pipe.
/// @param pipe_fds Capture pipe (read end, write end); used only when capturing.
/// @param setup Receives the file actions.
/// @return Whether every action could be added.
/// @throws None.
[[nodiscard]] bool add_file_actions(const SubprocessRequest &request, bool capture,
                                    const std::array<int, 2> &pipe_fds, SpawnSetup &setup)
{
    // posix_spawn's dup2 clears O_CLOEXEC on the target only.
    bool prepared = true;
    if (request.null_stdin)
        prepared = prepared && ::posix_spawn_file_actions_addopen(setup.actions(), STDIN_FILENO,
                                                                  "/dev/null", O_RDONLY, 0) == 0;
    if (capture)
        prepared =
            prepared &&
            ::posix_spawn_file_actions_adddup2(setup.actions(), pipe_fds[1], STDOUT_FILENO) == 0 &&
            ::posix_spawn_file_actions_adddup2(setup.actions(), pipe_fds[1], STDERR_FILENO) == 0;
    else if (request.output == SubprocessOutput::Discard)
        prepared =
            prepared &&
            ::posix_spawn_file_actions_addopen(setup.actions(), STDOUT_FILENO, "/dev/null",
                                               O_WRONLY, 0) == 0 &&
            ::posix_spawn_file_actions_adddup2(setup.actions(), STDOUT_FILENO, STDERR_FILENO) == 0;
    // Descriptors the parent opened without O_CLOEXEC (libraries, a stray
    // open()) are not inherited either, however high they are.
    prepared = prepared && ::posix_spawn_file_actions_addclosefrom_np(setup.actions(), 3) == 0;
    if (!request.working_directory.empty())
        prepared = prepared && ::posix_spawn_file_actions_addchdir_np(
                                   setup.actions(), request.working_directory.c_str()) == 0;
    return prepared;
}

/// @brief Sets the child's signal attributes (every signal at its default and unblocked)
/// and, for a timed command, starts the guard whose process group it joins.
/// @param request Timeout.
/// @param pipe_fds Capture pipe; both ends are closed when the guard cannot be started.
/// @param setup Receives the attributes.
/// @param guard Receives the process group guard of a timed command.
/// @return Whether every attribute could be set.
/// @throws std::runtime_error If the guard cannot be started.
[[nodiscard]] bool set_spawn_attributes(const SubprocessRequest &request,
                                        std::array<int, 2> &pipe_fds, SpawnSetup &setup,
                                        std::optional<GroupGuard> &guard)
{
    bool prepared = true;
    sigset_t all_signals;
    sigset_t no_signals;
    ::sigfillset(&all_signals);
    ::sigemptyset(&no_signals);
    // Untimed commands stay in the caller's group so terminal and job-runner
    // cancellation signals reach them, and inherited terminal input remains usable.
    // A timed command needs its own group to terminate its descendants; the
    // guard leading that group kills it if the caller ends first.
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
    if (request.timeout)
    {
        try
        {
            guard.emplace();
        }
        catch (const std::runtime_error &)
        {
            close_descriptor(pipe_fds[0]);
            close_descriptor(pipe_fds[1]);
            throw;
        }
        prepared = ::posix_spawnattr_setpgroup(setup.attributes(), guard->group()) == 0;
        flags |= POSIX_SPAWN_SETPGROUP;
    }
    prepared = prepared && ::posix_spawnattr_setsigdefault(setup.attributes(), &all_signals) == 0 &&
               ::posix_spawnattr_setsigmask(setup.attributes(), &no_signals) == 0 &&
               ::posix_spawnattr_setflags(setup.attributes(), flags) == 0;
    return prepared;
}

/// @brief Reads the child's output until the pipe closes, reading fails, or the deadline
/// passes.
/// @param request Output limit.
/// @param read_end Read end of the capture pipe.
/// @param deadline End of the timeout, if there is one.
/// @param result Receives the output up to the limit, and `timed_out` when the deadline
///        passed.
/// @throws std::bad_alloc If the output cannot be stored.
void read_captured_output(const SubprocessRequest &request, int read_end,
                          const std::optional<std::chrono::steady_clock::time_point> &deadline,
                          SubprocessResult &result)
{
    std::array<char, 8192> buffer{};
    for (;;)
    {
        int wait_ms = -1;
        if (deadline)
        {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                *deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0)
            {
                result.timed_out = true;
                break;
            }
            wait_ms = static_cast<int>(remaining.count());
        }
        pollfd descriptor{.fd = read_end, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&descriptor, 1, wait_ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            break;
        if (ready == 0)
        {
            result.timed_out = true;
            break;
        }
        const ssize_t count = ::read(read_end, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        const std::size_t room = request.output_limit > result.output.size()
                                     ? request.output_limit - result.output.size()
                                     : 0;
        result.output.append(buffer.data(), std::min(room, static_cast<std::size_t>(count)));
    }
}

/// @brief Reaps the command, killing its process group after a timeout first, and when the
/// deadline passes while waiting.
/// @param request Program, named in the error.
/// @param child Process of the command.
/// @param group Process group to kill: the guard's, or the command's own pid.
/// @param deadline End of the timeout, if there is one.
/// @param result Its `timed_out` is read, and set when the deadline passes while waiting.
/// @return Wait status of the command.
/// @throws std::runtime_error If waiting fails.
[[nodiscard]] int reap_child(const SubprocessRequest &request, pid_t child, pid_t group,
                             const std::optional<std::chrono::steady_clock::time_point> &deadline,
                             SubprocessResult &result)
{
    // Kill the entire group before reaping the command, even if it has
    // already exited and a descendant is keeping the capture pipe open.
    // Descendants are reaped by their own parent (or the system reaper).
    if (result.timed_out)
        ::kill(-group, SIGKILL);
    int status = 0;
    for (;;)
    {
        const bool poll_child = deadline && !result.timed_out;
        const pid_t waited = ::waitpid(child, &status, poll_child ? WNOHANG : 0);
        if (waited == child)
            break;
        if (waited < 0 && errno == EINTR)
            continue;
        if (waited < 0)
            throw std::runtime_error(std::string("Unable to wait for ") + request.argv.front() +
                                     ": " + errno_text(errno));
        // Still running, with a timeout and no captured output to watch.
        if (deadline && std::chrono::steady_clock::now() >= *deadline)
        {
            result.timed_out = true;
            ::kill(-group, SIGKILL);
        }
        else
            ::usleep(10000);
    }
    return status;
}
} // namespace

SubprocessResult run_subprocess(const SubprocessRequest &request)
{
    SubprocessResult result;
    if (request.argv.empty())
        throw std::runtime_error("No program to run.");

    if (request.timeout && !request.null_stdin)
        throw std::runtime_error("A timed subprocess cannot inherit terminal input.");

    // Everything is prepared before the child exists.
    std::vector<char *> argv;
    std::vector<std::string> environment_entries;
    std::vector<char *> envp;
    build_child_vectors(request, argv, environment_entries, envp);

    SpawnSetup setup;
    std::array<int, 2> pipe_fds{-1, -1};
    const bool capture = request.output == SubprocessOutput::Capture;
    if (capture && ::pipe2(pipe_fds.data(), O_CLOEXEC) != 0)
        throw std::runtime_error(std::string("Unable to create a pipe: ") + errno_text(errno));
    bool prepared = add_file_actions(request, capture, pipe_fds, setup);
    std::optional<GroupGuard> guard;
    prepared = prepared && set_spawn_attributes(request, pipe_fds, setup, guard);
    if (!prepared)
    {
        close_descriptor(pipe_fds[0]);
        close_descriptor(pipe_fds[1]);
        throw std::runtime_error("Unable to prepare a child process.");
    }

    pid_t child = -1;
    char **child_env = envp.empty() ? environ : envp.data();
    const bool search = request.argv.front().find('/') == std::string::npos;
    const int spawned = search ? ::posix_spawnp(&child, argv.front(), setup.actions(),
                                                setup.attributes(), argv.data(), child_env)
                               : ::posix_spawn(&child, argv.front(), setup.actions(),
                                               setup.attributes(), argv.data(), child_env);
    close_descriptor(pipe_fds[1]);
    if (spawned != 0)
    {
        close_descriptor(pipe_fds[0]);
        result.exit_code = 127;
        result.start_error = request.argv.front() + ": " + errno_text(spawned);
        if (capture)
            result.output = result.start_error + "\n";
        return result;
    }

    const auto deadline = request.timeout
                              ? std::optional(std::chrono::steady_clock::now() + *request.timeout)
                              : std::nullopt;
    if (capture)
    {
        read_captured_output(request, pipe_fds[0], deadline, result);
        close_descriptor(pipe_fds[0]);
    }

    const pid_t group = guard ? guard->group() : child;
    const int status = reap_child(request, child, group, deadline, result);
    if (result.timed_out)
    {
        result.exit_code = -1;
        return result;
    }
    if (WIFEXITED(status))
        result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.exit_code = 128 + WTERMSIG(status);
    return result;
}
} // namespace alfs::core
