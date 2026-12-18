#pragma once

/// @file TestSupport.hpp
/// @brief Checks, exit codes and process lookups shared by the tests.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace alfs::test
{
/// @brief Exit code CTest reports as "skipped" (`SKIP_RETURN_CODE` in tests/CMakeLists.txt).
///
/// @details A test whose whole subject is unavailable here (no user
/// namespaces, no overlayfs) returns this instead of passing silently.
inline constexpr int kSkipExitCode = 77;

/// @brief Throws when a test condition is false, naming where it was checked.
///
/// @param condition Checked condition.
/// @param message What was expected.
/// @param where Call site, filled in by the compiler.
/// @throws std::runtime_error `<file>:<line>: <message>` if @p condition is false.
inline void require(bool condition, std::string_view message,
                    const std::source_location where = std::source_location::current())
{
    if (!condition)
    {
        throw std::runtime_error(std::string(where.file_name()) + ":" +
                                 std::to_string(where.line()) + ": " + std::string(message));
    }
}

/// @brief Reports a check this host cannot run, and fails when every check must run.
///
/// @details Some checks need host features (user extended attributes, an
/// unprivileged mount namespace, a supplementary group). Without them the
/// rest of the test still runs and passes, but the skip is printed as
/// `[SKIP] <reason>`. With `ALFS_TEST_REQUIRE_ALL=1` (for runners known to
/// have the features) a skip is a failure instead of a silent pass.
///
/// @param reason What the check needs.
/// @param where Call site, filled in by the compiler.
/// @throws std::runtime_error If `ALFS_TEST_REQUIRE_ALL` is set to a non-empty value.
inline void skip_check(std::string_view reason,
                       const std::source_location where = std::source_location::current())
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read before tests start threads.
    if (const char *strict = std::getenv("ALFS_TEST_REQUIRE_ALL");
        strict != nullptr && *strict != '\0')
        require(false,
                "check skipped although ALFS_TEST_REQUIRE_ALL is set: " + std::string(reason),
                where);
    std::cout << "[SKIP] " << reason << '\n';
}

/// @brief Tells whether a process whose command line contains a text is running.
///
/// @details Processes come and go while /proc is read: a read of one that
/// has just exited fails with ESRCH, which std::ifstream turns into an
/// exception, so the file is read with read(2) and such a process skipped.
/// @param needle Text to look for in `/proc/<pid>/cmdline` (arguments joined by spaces).
/// @return True when such a process exists.
/// @throws None.
inline bool process_running_with(std::string_view needle)
{
    std::error_code error;
    std::filesystem::directory_iterator entry("/proc", error);
    for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
    {
        const int descriptor = ::open((entry->path() / "cmdline").c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0)
            continue;
        std::string command_line;
        std::array<char, 4096> buffer{};
        ssize_t count = 0;
        while ((count = ::read(descriptor, buffer.data(), buffer.size())) > 0)
            command_line.append(buffer.data(), static_cast<std::size_t>(count));
        ::close(descriptor);
        std::ranges::replace(command_line, '\0', ' ');
        if (command_line.find(needle) != std::string::npos)
            return true;
    }
    return false;
}
} // namespace alfs::test
