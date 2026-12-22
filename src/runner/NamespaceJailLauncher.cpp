#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "NamespaceJailDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief `LANDLOCK_CREATE_RULESET_VERSION` of `<linux/landlock.h>`: landlock_create_ruleset()
///        returns the kernel's Landlock ABI version.
constexpr unsigned int kLandlockCreateRulesetVersion = 1U;

/// @brief `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET` (bit 0): no connection to, and no datagram
///        for, an abstract UNIX socket created outside the Landlock domain.
constexpr std::uint64_t kLandlockScopeAbstractUnixSocket = 1U;

/// @brief `struct landlock_ruleset_attr` of Landlock ABI 6 (`<linux/landlock.h>` of Linux
///        6.12), spelled out so that alfs-next builds with older kernel headers too.
struct LandlockRulesetAttr
{
    /// @brief File system accesses the ruleset handles (`LANDLOCK_ACCESS_FS_*`).
    std::uint64_t handled_access_fs;
    /// @brief Network accesses the ruleset handles (`LANDLOCK_ACCESS_NET_*`).
    std::uint64_t handled_access_net;
    /// @brief IPC scopes of the ruleset (`LANDLOCK_SCOPE_*`).
    std::uint64_t scoped;
};

/// @brief The ruleset of a networked sandbox: it scopes abstract UNIX sockets and handles no
///        access, so bwrap may still mount file systems and change its root.
constexpr LandlockRulesetAttr kAbstractSocketRuleset{
    .handled_access_fs = 0, .handled_access_net = 0, .scoped = kLandlockScopeAbstractUnixSocket};

/// @brief Keeps the calling process, and everything it executes, off the abstract UNIX
///        sockets created outside the new Landlock domain.
///
/// @details A Landlock domain survives `execve`, namespace changes, and `fork`, and
/// cannot be left, so bwrap and every program of the sandbox inherit it; abstract
/// sockets their own processes create stay usable. `landlock_restrict_self()` needs
/// `no_new_privs` (or `CAP_SYS_ADMIN`); bwrap sets it for the sandbox anyway, so only
/// a set-user-ID bwrap, which then runs unprivileged, notices it. System calls only:
/// async-signal-safe.
///
/// @return True when the scope is in force.
/// @throws None.
bool scope_abstract_sockets() noexcept
{
    const long ruleset = ::syscall(SYS_landlock_create_ruleset, &kAbstractSocketRuleset,
                                   sizeof kAbstractSocketRuleset, 0U);
    if (ruleset < 0)
        return false;
    const bool scoped = ::prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) == 0 &&
                        ::syscall(SYS_landlock_restrict_self, ruleset, 0U) == 0;
    ::close(static_cast<int>(ruleset));
    return scoped;
}

/// @brief Kills every process that is currently a child of the calling process.
///
/// @details After a stop, processes bwrap left behind are reparented to the
/// subreaper; one that had not yet armed `--die-with-parent` would otherwise
/// keep running. Reads `/proc/thread-self/children`; without it the caller
/// just waits for them. Only async-signal-safe calls.
/// @throws None.
void kill_reparented_children() noexcept
{
    const int descriptor = ::open("/proc/thread-self/children", O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return;
    std::array<char, 4096> buffer{};
    pid_t child = 0;
    bool in_number = false;
    while (true)
    {
        const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        for (ssize_t index = 0; index < count; ++index)
        {
            const char character = buffer[static_cast<std::size_t>(index)];
            if (character >= '0' && character <= '9')
            {
                child = child * 10 + (character - '0');
                in_number = true;
            }
            else if (in_number)
            {
                (void)::kill(child, SIGKILL);
                child = 0;
                in_number = false;
            }
        }
    }
    if (in_number)
        (void)::kill(child, SIGKILL);
    ::close(descriptor);
}

/// @brief Executes bwrap in the forked sandbox child; never returns.
///
/// @details Sets the sandbox's personality and its abstract socket scope first.
/// Both are plain system calls: async-signal-safe like everything else here. A
/// scope that cannot be applied ends the child instead of running unscoped.
///
/// @param argv Null-terminated bwrap argument vector.
/// @param persona Personality bwrap and the sandbox's programs run with.
/// @param sockets Abstract socket scope of bwrap and the sandbox's programs.
/// @throws None (does not return).
[[noreturn]] void exec_sandbox(char *const *argv, detail::SandboxPersonality persona,
                               detail::AbstractSocketScope sockets)
{
    if (persona == detail::SandboxPersonality::Linux32 && ::personality(PER_LINUX32) == -1)
    {
        constexpr std::string_view kPersonalityFailed =
            "bwrap: unable to set the 32-bit personality (PER_LINUX32)\n";
        (void)(::write(STDERR_FILENO, kPersonalityFailed.data(), kPersonalityFailed.size()) == 0);
        _exit(126);
    }
    if (sockets == detail::AbstractSocketScope::Scoped && !scope_abstract_sockets())
    {
        constexpr std::string_view kScopeFailed =
            "bwrap: unable to keep the sandbox off the host's abstract UNIX sockets (Landlock)\n";
        (void)(::write(STDERR_FILENO, kScopeFailed.data(), kScopeFailed.size()) == 0);
        _exit(126);
    }
    execvp(argv[0], argv);
    constexpr std::string_view kExecFailed = "bwrap: unable to execute the sandbox\n";
    (void)(::write(STDERR_FILENO, kExecFailed.data(), kExecFailed.size()) == 0);
    _exit(127);
}
} // namespace

int landlock_abi_version()
{
    // ENOSYS before Linux 5.13, EOPNOTSUPP when Landlock is turned off at boot.
    const long version = ::syscall(SYS_landlock_create_ruleset, nullptr, std::size_t{0},
                                   kLandlockCreateRulesetVersion);
    return version > 0 ? static_cast<int>(version) : 0;
}

namespace detail
{
AbstractSocketScope abstract_socket_scope(bool network)
{
    if (!network)
        return AbstractSocketScope::Unscoped;
    static const bool scopable = landlock_abi_version() >= kAbstractSocketScopeLandlockAbi;
    if (scopable)
        return AbstractSocketScope::Scoped;
    // Once per process: every networked package of the run is exposed the same way.
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
    {
        const std::string warning =
            "This kernel cannot keep build steps that use the network off the host's abstract "
            "UNIX sockets (Landlock ABI " +
            std::to_string(kAbstractSocketScopeLandlockAbi) +
            ", Linux 6.12, is missing): they can connect to services listening on one, such as "
            "an X server. 'build --offline' refuses packages that need the network.";
        std::cerr << "[WARN] " << warning << '\n';
        EventStream::process().message("warning", warning);
    }
    return AbstractSocketScope::Unscoped;
}

void reset_signals_for_sandbox() noexcept
{
    struct sigaction action = {};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    for (int signal_number = 1; signal_number < NSIG; ++signal_number)
    {
        if (signal_number != SIGKILL && signal_number != SIGSTOP)
            (void)::sigaction(signal_number, &action, nullptr);
    }
    sigset_t unblocked;
    sigemptyset(&unblocked);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child has one thread.
    (void)::sigprocmask(SIG_SETMASK, &unblocked, nullptr);
}

[[noreturn]] void run_reaping_sandbox(char *const *argv, pid_t parent, SandboxPersonality persona,
                                      AbstractSocketScope sockets)
{
    // Follow alfs-next if it dies, as bwrap's --die-with-parent does.
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
        ::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
        _exit(126);
    sigset_t awaited;
    sigemptyset(&awaited);
    sigaddset(&awaited, SIGINT);
    sigaddset(&awaited, SIGTERM);
    sigaddset(&awaited, SIGCHLD);
    sigset_t unblocked;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked launcher has one thread.
    if (::sigprocmask(SIG_BLOCK, &awaited, &unblocked) != 0)
        _exit(126);
    const pid_t sandbox = ::fork();
    if (sandbox < 0)
        _exit(126);
    if (sandbox == 0)
    {
        // A blocked signal mask survives execve: bwrap and the book commands
        // get the launcher's original (empty) mask back.
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child has one thread.
        (void)::sigprocmask(SIG_SETMASK, &unblocked, nullptr);
        exec_sandbox(argv, persona, sockets);
    }
    int sandbox_status = 0;
    bool sandbox_reaped = false;
    bool stop_requested = false;
    bool sandbox_killed = false;
    while (true)
    {
        // Reap everything that has exited; done once no child is left.
        bool children_left = true;
        while (true)
        {
            int status = 0;
            const pid_t reaped = ::waitpid(-1, &status, WNOHANG);
            if (reaped > 0)
            {
                if (reaped == sandbox)
                {
                    sandbox_status = status;
                    sandbox_reaped = true;
                }
                continue;
            }
            if (reaped < 0 && errno == EINTR)
                continue;
            children_left = reaped == 0;
            break;
        }
        if (!children_left)
            break;
        if (stop_requested && !sandbox_killed)
        {
            // A reaped PID may already belong to another process: signal bwrap only while it is
            // unreaped, but still kill what was reparented to the launcher.
            if (!sandbox_reaped)
                (void)::kill(sandbox, SIGKILL);
            sandbox_killed = true;
        }
        if (sandbox_killed)
            kill_reparented_children();
        // Pending since the reaping above if anything happened meanwhile.
        const int received = ::sigwaitinfo(&awaited, nullptr);
        if (received == SIGINT || received == SIGTERM)
            stop_requested = true;
    }
    if (WIFSIGNALED(sandbox_status))
    {
        (void)std::signal(WTERMSIG(sandbox_status), SIG_DFL);
        (void)std::raise(WTERMSIG(sandbox_status));
    }
    _exit(WIFEXITED(sandbox_status) ? WEXITSTATUS(sandbox_status) : 126);
}

void terminate_sandbox_on_stop(pid_t pid,
                               std::optional<std::chrono::steady_clock::time_point> &last_sent)
{
    if (!build_stop_requested())
        return;
    const auto now = std::chrono::steady_clock::now();
    if (last_sent && now - *last_sent < std::chrono::seconds(1))
        return;
    (void)::kill(pid, SIGTERM);
    last_sent = now;
}

int wait_for_sandbox(pid_t pid, std::int64_t &peak_rss_kb,
                     std::optional<std::chrono::steady_clock::time_point> &stop_sent)
{
    constexpr long kFirstPollNs = 1'000'000L;
    constexpr long kLongestPollNs = 100'000'000L;
    int status = 0;
    rusage usage{};
    long interval_ns = kFirstPollNs;
    while (true)
    {
        const pid_t reaped = ::wait4(pid, &status, WNOHANG, &usage);
        if (reaped == pid)
            break;
        if (reaped < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("waitpid() failed for build sandbox");
        }
        terminate_sandbox_on_stop(pid, stop_sent);
        const timespec pause{.tv_sec = 0, .tv_nsec = interval_ns};
        (void)::nanosleep(&pause, nullptr);
        interval_ns = std::min(interval_ns * 2, kLongestPollNs);
    }
    // glibc declares ru_maxrss inside a union (for x32); it is a plain field.
    peak_rss_kb = static_cast<std::int64_t>(
        usage.ru_maxrss); // NOLINT(cppcoreguidelines-pro-type-union-access)
    return status;
}
} // namespace detail
} // namespace alfs::runner
