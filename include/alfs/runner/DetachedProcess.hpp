#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <sys/types.h>

namespace alfs::runner
{

/// @brief Starts a program that keeps running after the caller exits.
///
/// @details The program runs in its own session and process group (its process
/// ID is the group ID), with standard input from `/dev/null` and standard
/// output and error appended to @p output. The caller does not wait for it:
/// an intermediate process exits at once, so the program is reparented and
/// never becomes a zombie of the caller. Descriptors above 2 are closed and
/// signal dispositions and the mask are reset to the defaults.
///
/// @param argv Program and arguments; looked up in `PATH`.
/// @param output File for standard output and error; created when missing.
/// @return Process ID (and process group ID) of the program.
/// @throws std::runtime_error If @p argv is empty, the output cannot be opened, or the program
///         cannot be started.
pid_t start_detached(const std::vector<std::string> &argv, const std::filesystem::path &output);

/// @brief Tells whether a process exists.
/// @param pid Process ID.
/// @return True when the process exists (even when owned by another user).
/// @throws None.
[[nodiscard]] bool process_alive(pid_t pid);

} // namespace alfs::runner
