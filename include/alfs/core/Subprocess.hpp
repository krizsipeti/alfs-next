#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace alfs::core
{
/// @brief Where a child's standard output and error go.
enum class SubprocessOutput
{
    /// @brief The parent's own streams.
    Inherit,
    /// @brief Both streams into SubprocessResult::output.
    Capture,
    /// @brief Both streams discarded.
    Discard,
};

/// @brief A program to run and how.
struct SubprocessRequest
{
    /// @brief Program followed by its arguments; a name without `/` is looked up in PATH.
    std::vector<std::string> argv;
    /// @brief Where standard output and error go.
    SubprocessOutput output = SubprocessOutput::Capture;
    /// @brief Gives the child /dev/null as standard input instead of the parent's.
    bool null_stdin = true;
    /// @brief `NAME=value` entries that replace or extend the parent's environment.
    std::vector<std::string> environment;
    /// @brief Working directory of the child; empty keeps the parent's.
    std::filesystem::path working_directory;
    /// @brief Kills the child process group (SIGKILL) when it runs longer.
    /// Timed commands require null_stdin and do not receive signals sent to the caller's group;
    /// a guard process kills their group when the caller ends before them.
    std::optional<std::chrono::milliseconds> timeout;
    /// @brief Most bytes of captured output kept; the rest is read and dropped.
    std::size_t output_limit = std::size_t{16} * 1024 * 1024;
};

/// @brief How a child ended.
struct SubprocessResult
{
    /// @brief Exit status; 127 when it could not be started, 128 + signal after a signal,
    ///        -1 after a timeout.
    int exit_code = -1;
    /// @brief Captured standard output and error (SubprocessOutput::Capture).
    std::string output;
    /// @brief Whether the timeout killed the child.
    bool timed_out = false;
    /// @brief Why the program could not be started (with exit_code 127), else empty.
    std::string start_error;
};

/// @brief Runs a program and waits for it.
///
/// @details Uses posix_spawn: nothing runs in a forked copy of a
/// multithreaded process, every descriptor the parent opened is closed in the
/// child (pipes are O_CLOEXEC), and every signal is reset to its default and
/// unblocked, so a parent that ignores SIGPIPE (`--events`) does not pass that
/// on to the program. Reads retry EINTR, and the child is always reaped.
///
/// @param request Program, streams, environment, directory, and timeout.
/// @return Exit status and captured output.
/// @throws std::runtime_error If a pipe cannot be created, waiting fails, or a timeout
///         is combined with inherited stdin.
[[nodiscard]] SubprocessResult run_subprocess(const SubprocessRequest &request);
} // namespace alfs::core
