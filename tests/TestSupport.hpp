#pragma once

/// @file TestSupport.hpp
/// @brief Checks, the case runner, exit codes and process lookups shared by the tests.

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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

/// @brief Runs the cases of one test program, each on its own, and reports every failure.
///
/// @details A case is a function that checks one behavior. A failed check
/// (an exception) ends only its own case: the runner prints
/// `[FAIL] <case>: <message>` and goes on with the next case, so one run
/// shows every failing case, and the program exits non-zero at the end.
/// Arguments that do not start with `-`, and the `ALFS_TEST_FILTER`
/// environment variable, select the cases whose names contain one of them
/// (`test_resume grouped`, or `ALFS_TEST_FILTER=grouped ctest -R BuildResume`);
/// `--list` prints the case names instead of running them. Other options
/// (such as `--real-sandbox`) are the test program's own.
///
/// Output is flushed before each case starts: a forked child that exits
/// with buffered output (the sandbox launcher under ThreadSanitizer) would
/// write it into the case's own logs.
class CaseRunner
{
public:
    /// @brief Reads the case filter from the program's arguments and the environment.
    ///
    /// @param argc Argument count of `main()`.
    /// @param argv Arguments of `main()`.
    CaseRunner(int argc, char **argv)
    {
        const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
        if (!arguments.empty() && arguments.front() != nullptr)
            program_ = std::filesystem::path(arguments.front()).filename().string();
        for (const char *argument : arguments.subspan(arguments.empty() ? 0 : 1))
        {
            const std::string_view text = argument;
            if (text == "--list")
                list_ = true;
            else if (!text.empty() && !text.starts_with('-'))
                filters_.emplace_back(text);
        }
        // NOLINTNEXTLINE(concurrency-mt-unsafe): read before the cases start threads.
        if (const char *filter = std::getenv("ALFS_TEST_FILTER");
            filter != nullptr && *filter != '\0')
            filters_.emplace_back(filter);
    }

    /// @brief Runs one case unless the filter leaves it out; a failure is recorded, not thrown.
    ///
    /// @param name Case name, unique within the program.
    /// @param body The case: any callable without arguments.
    template <std::invocable Body>
    void run(std::string_view name, Body &&body)
    {
        if (!selected(name))
            return;
        ++selected_;
        if (list_)
        {
            std::cout << name << '\n';
            return;
        }
        std::cout << "[CASE] " << name << '\n' << std::flush;
        const auto started = std::chrono::steady_clock::now();
        std::string failure;
        try
        {
            std::forward<Body>(body)();
        }
        catch (const std::exception &error)
        {
            failure = error.what();
            if (failure.empty())
                failure = "an exception without a message";
        }
        catch (...)
        {
            failure = "an exception that is no std::exception";
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        if (failure.empty())
        {
            std::cout << "[PASS] " << name << " (" << elapsed.count() << " ms)\n" << std::flush;
            return;
        }
        failed_.emplace_back(name);
        std::cout << std::flush;
        std::cerr << "[FAIL] " << name << " (" << elapsed.count() << " ms): " << failure << '\n';
    }

    /// @brief Prints the summary of the run.
    ///
    /// @return 0 when every case that ran passed (or with `--list`), 1 when one
    ///         failed, kSkipExitCode when the filter selected no case.
    [[nodiscard]] int finish() const
    {
        if (list_)
            return 0;
        if (selected_ == 0)
        {
            std::cout << "[SKIP] no case of " << program_ << " matches the filter\n";
            return kSkipExitCode;
        }
        if (failed_.empty())
        {
            std::cout << program_ << ": " << selected_ << (selected_ == 1 ? " case" : " cases")
                      << " passed\n";
            return 0;
        }
        std::cout << std::flush;
        std::cerr << program_ << ": " << failed_.size() << " of " << selected_
                  << (selected_ == 1 ? " case" : " cases") << " failed:";
        for (const std::string &name : failed_)
            std::cerr << ' ' << name;
        std::cerr << '\n';
        return 1;
    }

private:
    /// @brief Tells whether the filter selects a case.
    ///
    /// @param name Case name.
    /// @return True without a filter, or when the name contains one of its texts.
    [[nodiscard]] bool selected(std::string_view name) const
    {
        return filters_.empty() ||
               std::ranges::any_of(filters_, [name](const std::string &text)
                                   { return name.find(text) != std::string_view::npos; });
    }

    std::string program_ = "test";     ///< File name of the test program.
    std::vector<std::string> filters_; ///< Texts one of which a selected case name contains.
    std::vector<std::string> failed_;  ///< Names of the cases that failed, in run order.
    std::size_t selected_ = 0;         ///< Number of cases the filter selected.
    bool list_ = false;                ///< Print the selected case names instead of running them.
};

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
