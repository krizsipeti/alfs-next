#pragma once

/// @file
/// @brief Internal declarations shared by the NamespaceJail*.cpp files; not installed.

#include <chrono>
#include <cstdint>
#include <optional>

#include <sys/types.h>

/// @brief Helpers shared between the NamespaceJail implementation files.
namespace alfs::runner::detail
{

/// @brief How the programs of a sandbox see the machine they run on (personality(2)).
enum class SandboxPersonality : std::uint8_t
{
    /// @brief Unchanged: `uname()` reports the build host's machine.
    Native,
    /// @brief `PER_LINUX32`: `uname()` reports `i686`, as on a 32-bit x86 system. Set for
    ///        the chroot steps of a 32-bit x86 plan on an x86_64 host; inherited by every
    ///        process of the sandbox, 64-bit ones included.
    Linux32,
};

/// @brief Gives the forked sandbox launcher default signal handling.
///
/// @details alfs-builder catches `SIGINT` and `SIGUSR1` and, with `--events`,
/// ignores `SIGPIPE`. A caught handler would keep the launcher alive on
/// Ctrl+C, and an ignored signal stays ignored across `execve`, so every
/// book command (`cmd | head`, test suites expecting `SIGPIPE`) would run
/// with it. Every signal is reset to its default action and unblocked.
/// Called in the forked child: only async-signal-safe calls.
/// @throws None.
void reset_signals_for_sandbox() noexcept;

/// @brief Starts bwrap below a subreaper that reaps the whole sandbox tree, then exits like bwrap.
///
/// @details With `--unshare-pid`, bwrap's own parent process does not reap
/// the namespace's init, so the init's memory would be lost to `wait4` of
/// bwrap. This process becomes a child subreaper, runs bwrap as its child,
/// and reaps every orphaned descendant before it exits, so its `ru_maxrss`
/// covers all commands. It exits with bwrap's status, or dies by bwrap's
/// signal. Called in the forked child: only async-signal-safe calls.
///
/// On `SIGINT` or `SIGTERM` it kills bwrap, then kills and reaps whatever
/// was reparented to it, and exits. It does not just die: bwrap might not
/// have armed its `--die-with-parent` yet, and the sandbox would then
/// outlive the build.
///
/// The launcher keeps `SIGINT`, `SIGTERM` and `SIGCHLD` blocked and takes
/// them with `sigwaitinfo()` after reaping what has exited. A handler that
/// sets a flag checked before a blocking `wait()` loses a signal that arrives
/// between the check and the call: the stop then waited for the package to
/// finish. A blocked signal stays pending until `sigwaitinfo()` takes it, so
/// none is lost, also before bwrap is started.
///
/// The bwrap child sets @p persona right before it executes bwrap; with
/// `Linux32`, bwrap and every program of the sandbox inherit it.
///
/// @param argv Null-terminated bwrap argument vector.
/// @param parent Process ID of alfs-next, taken before the fork.
/// @param persona Personality of bwrap and the sandbox's programs.
/// @throws None (does not return).
[[noreturn]] void run_reaping_sandbox(char *const *argv, pid_t parent, SandboxPersonality persona);

/// @brief Ends a running sandbox once a build stop was requested.
///
/// @details A `SIGINT` sent only to alfs-builder (not to its process group)
/// would otherwise leave the package running until it finishes. The
/// launcher kills bwrap when it gets `SIGTERM`; the signal is repeated about
/// once a second in case it arrived just before the launcher began waiting.
/// @param pid Sandbox launcher process.
/// @param last_sent When the signal was last sent; empty before the first.
/// @throws None.
void terminate_sandbox_on_stop(pid_t pid,
                               std::optional<std::chrono::steady_clock::time_point> &last_sent);

/// @brief Waits for the sandbox process and reads its peak memory.
///
/// @details Polls with a short, growing interval instead of blocking, so a
/// stop request is noticed even though alfs-builder's handlers restart
/// interrupted system calls; quick commands still return within about a
/// millisecond.
///
/// @param pid Sandbox process.
/// @param peak_rss_kb Receives `ru_maxrss` (KiB) of the process and its reaped descendants.
/// @param stop_sent When the sandbox was last told to stop, if it was.
/// @return Raw wait status.
/// @throws std::runtime_error If waiting fails.
int wait_for_sandbox(pid_t pid, std::int64_t &peak_rss_kb,
                     std::optional<std::chrono::steady_clock::time_point> &stop_sent);

} // namespace alfs::runner::detail
