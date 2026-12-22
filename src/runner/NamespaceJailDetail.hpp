#pragma once

/// @file
/// @brief Internal declarations shared by the NamespaceJail*.cpp files; not installed.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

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

/// @brief Whether a sandbox may connect to abstract UNIX sockets created outside it.
///
/// @details Abstract socket names (an X server's `@/tmp/.X11-unix/X0`) belong to
/// the network namespace, not to the file system, so an empty `/tmp` and `/run`
/// do not hide them. A sandbox with a network namespace of its own sees only the
/// names its own processes create; a networked one shares the host's.
enum class AbstractSocketScope : std::uint8_t
{
    /// @brief No restriction: the sandbox has its own network namespace, or the
    ///        kernel cannot scope them.
    Unscoped,
    /// @brief Landlock's `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET`: the sandbox's
    ///        programs connect (and send datagrams) only to abstract sockets created
    ///        inside the sandbox.
    Scoped,
};

/// @brief Chooses the abstract socket scope of a sandbox run; called before the fork.
///
/// @details A networked run is scoped when the kernel has Landlock ABI
/// kAbstractSocketScopeLandlockAbi (Linux 6.12); otherwise the first networked run
/// of the process prints a warning (also a `warning` message event) and runs
/// unscoped. A run without the network has a network namespace of its own and
/// needs no scope.
///
/// @param network True when the run shares the host's network namespace.
/// @return The scope the sandbox launcher applies.
/// @throws None.
[[nodiscard]] AbstractSocketScope abstract_socket_scope(bool network);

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
/// The bwrap child sets @p persona and applies @p sockets right before it
/// executes bwrap; bwrap and every program of the sandbox inherit both. A scope
/// it cannot apply ends the child with status 126 instead of running unscoped.
///
/// @param argv Null-terminated bwrap argument vector.
/// @param parent Process ID of alfs-next, taken before the fork.
/// @param persona Personality of bwrap and the sandbox's programs.
/// @param sockets Abstract socket scope of the sandbox (abstract_socket_scope()).
/// @throws None (does not return).
[[noreturn]] void run_reaping_sandbox(char *const *argv, pid_t parent, SandboxPersonality persona,
                                      AbstractSocketScope sockets);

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

/// @brief Runs a finished bwrap argument vector below the reaping launcher and waits for it.
///
/// @details Opens @p log_file for appending and, for a verbose run, a pipe, and builds `argv`
/// from @p args before `fork()`, since the child may only make async-signal-safe calls. Right
/// before the fork it chooses the abstract socket scope (abstract_socket_scope()). The child
/// reads /dev/null, writes its output to the log (or the pipe), sets umask 022, keeps only the
/// standard descriptors, resets its signals, and runs run_reaping_sandbox(). The parent of a
/// verbose run copies the output to the log and the terminal, ending the sandbox when a stop
/// is requested (terminate_sandbox_on_stop()), and then waits with wait_for_sandbox().
/// Defined in NamespaceJailProcess.cpp.
///
/// @param args bwrap argument vector, program name first; its strings back `argv`.
/// @param log_file Optional file receiving combined command output.
/// @param verbose Whether command output is also streamed to the terminal.
/// @param persona Personality of bwrap and the sandbox's programs.
/// @param network True when the run shares the host's network namespace.
/// @param peak_rss_kb Receives the peak memory of the run (see wait_for_sandbox()).
/// @return Process exit status, or -1 if the process did not exit normally.
/// @throws std::runtime_error If the log or the pipe cannot be opened, or process creation,
///         output capture, or waiting fails.
[[nodiscard]] int run_sandbox(std::vector<std::string> &args, const std::filesystem::path &log_file,
                              bool verbose, SandboxPersonality persona, bool network,
                              std::int64_t &peak_rss_kb);

} // namespace alfs::runner::detail
