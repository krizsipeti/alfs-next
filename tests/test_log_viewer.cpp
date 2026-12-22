#include "alfs/tui/LogViewer.hpp"

#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::tui::LogIndex;
using alfs::tui::LogViewer;

using alfs::test::require;

/// Whether ASan or TSan instruments this build: GCC defines `__SANITIZE_*__`, Clang answers
/// `__has_feature`.
constexpr bool kSanitizedBuild =
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    true;
#else
    false;
#endif
#else
    false;
#endif

/// Seconds a 40 MB log may take to index and search: 20, or 180 under a sanitizer. An unoptimized
/// ASan build takes 18 s alone on an idle 6-core machine, but 33 s on a loaded one, about 60 s
/// beside the other tests, and up to 86 s beside a compiler. Quadratic work over 400 000 lines
/// (some 10^11 steps) still takes far longer, or reaches the 300 s ctest timeout.
constexpr double kLargeLogSeconds = kSanitizedBuild ? 180.0 : 20.0;

/// @brief Creates an empty scratch directory.
/// @return Directory path.
/// @throws std::filesystem::filesystem_error If it cannot be created.
fs::path scratch_directory()
{
    const fs::path directory = alfs::test::make_temp_dir("alfs-log-viewer");
    fs::create_directories(directory);
    return directory;
}

/// @brief Appends text to a file.
/// @param path File.
/// @param text Text.
/// @throws None.
void append(const fs::path &path, const std::string &text)
{
    std::ofstream(path, std::ios::app | std::ios::binary) << text;
}

/// @brief Writes `line 1` ... `line N`, one per line.
/// @param path File (replaced).
/// @param count Lines.
/// @throws None.
void write_numbered(const fs::path &path, std::size_t count)
{
    std::ofstream output(path, std::ios::trunc | std::ios::binary);
    for (std::size_t line = 1; line <= count; ++line)
    {
        output << "line " << line << '\n';
    }
}

/// @brief Checks indexing, reading, a growing file, an unterminated line, and truncation.
/// @param directory Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_index(const fs::path &directory)
{
    const fs::path log = directory / "index.log";
    LogIndex missing(directory / "absent.log");
    require(!missing.refresh() && missing.line_count() == 0, "a missing file has no lines");

    write_numbered(log, 100000);
    LogIndex index(log);
    require(index.refresh() && index.line_count() == 100000, "every line is indexed");
    const std::vector<std::string> window = index.read_lines(49999, 3);
    require(window.size() == 3 && window[0] == "line 50000" && window[2] == "line 50002",
            "a window is read from the middle of the file");
    require(index.read_lines(99999, 10).size() == 1, "a window stops at the last line");

    append(log, "partial");
    require(index.refresh() && index.line_count() == 100001 &&
                index.read_lines(100000, 1).at(0) == "partial",
            "an unterminated last line counts as a line");
    append(log, " done\nnext\n");
    require(index.refresh() && index.line_count() == 100002 &&
                index.read_lines(100000, 2).at(0) == "partial done",
            "appended bytes complete the last line and add new ones");
    require(!index.refresh(), "an unchanged file reports no change");

    write_numbered(log, 3);
    require(index.refresh() && index.line_count() == 3, "a truncated file is indexed again");

    std::ofstream(log, std::ios::trunc) << "\x1b[31mred\x1b[0m\r\n" << std::string(5000, 'x');
    require(index.refresh() && index.read_lines(0, 1).at(0) == "red",
            "control sequences and carriage returns are removed");
    require(index.read_lines(1, 1).at(0).size() == alfs::tui::kLogLineLimit, "long lines are cut");
}

/// @brief Checks term matching, smart case, and the error-line patterns.
/// @throws std::runtime_error If a check fails.
void test_matching()
{
    const auto spans = alfs::tui::find_term("Error error ERROR", "error");
    require(spans.size() == 3 && spans[1].first == 6 && spans[1].second == 5,
            "a lower-case term matches every case");
    require(alfs::tui::find_term("Error error ERROR", "Error").size() == 1,
            "a term with an upper-case letter matches exactly");
    require(alfs::tui::find_term("aaaa", "aa").size() == 2, "matches do not overlap");

    for (const char *line :
         {"foo.c:12:3: error: expected ';'", "make[2]: *** [Makefile:400: all] Error 2",
          "configure: error: C compiler cannot create executables", "FAIL: t0001.sh",
          "# of FAILED tests: 2", "[ERROR] Package blfs:x failed with exit code 2",
          "[SOURCES] Failed preparing sources for blfs:keyutils:"})
    {
        require(alfs::tui::is_error_line(line), std::string("an error line: ") + line);
    }
    for (const char *line : {"checking for error.h... yes", "gcc -Werror=format -c x.c",
                             "# FAIL:  0", "make: Entering directory '/sources'"})
    {
        require(!alfs::tui::is_error_line(line), std::string("not an error line: ") + line);
    }
}

/// @brief Checks follow mode while the file grows, scrolling, and End.
/// @param directory Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_follow(const fs::path &directory)
{
    const fs::path log = directory / "follow.log";
    write_numbered(log, 50);
    LogViewer viewer;
    viewer.open(log);
    viewer.set_rows(10);
    require(viewer.following() && viewer.top() == 40, "a new log shows its end");
    require(viewer.visible_lines().back() == "line 50", "the last line is visible");

    append(log, "line 51\nline 52\n");
    static_cast<void>(viewer.refresh());
    require(viewer.top() == 42 && viewer.visible_lines().back() == "line 52",
            "following keeps the end in view while the log grows");

    viewer.scroll(-5);
    require(!viewer.following() && viewer.top() == 37, "scrolling up stops following");
    append(log, "line 53\n");
    static_cast<void>(viewer.refresh());
    require(viewer.top() == 37, "the view stays put while not following");
    viewer.page(true);
    viewer.page(true);
    require(viewer.top() == 43 && !viewer.following(),
            "paging down stops at the end without following again");
    viewer.home();
    require(viewer.top() == 0, "Home shows the first line");
    viewer.end();
    require(viewer.following() && viewer.top() == 43, "End follows again");

    viewer.open(log);
    require(viewer.top() == 43, "opening the same file keeps the position");
    viewer.open(directory / "other.log");
    require(viewer.line_count() == 0 && viewer.following(), "another file starts over");
}

/// @brief Checks searching both ways, n/N, wrapping, not found, the prompt, and errors.
/// @param directory Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_search(const fs::path &directory)
{
    const fs::path log = directory / "search.log";
    std::ofstream(log, std::ios::trunc)
        << "start\nchecking foo\nfoo.c:1:1: error: bad\nmiddle\nFOO again\n"
        << "make: *** [all] Error 1\nend\n";
    LogViewer viewer;
    viewer.open(log);
    viewer.set_rows(2);
    viewer.home();
    require(viewer.search("foo", true) && viewer.match_line() == std::optional<std::size_t>(1),
            "a forward search finds the first match from the top");
    require(!viewer.following(), "a search stops following");
    require(viewer.repeat_search(false) && viewer.match_line() == std::optional<std::size_t>(2),
            "n finds the next match");
    require(viewer.repeat_search(false) && viewer.match_line() == std::optional<std::size_t>(4),
            "smart case matches FOO for a lower-case term");
    require(viewer.top() <= 4 && viewer.top() + viewer.rows() > 4, "the match is in view");
    require(viewer.repeat_search(false) && viewer.match_line() == std::optional<std::size_t>(1) &&
                viewer.message() == "Search wrapped to the top",
            "the search wraps around the end");
    require(viewer.repeat_search(true) && viewer.match_line() == std::optional<std::size_t>(4),
            "N searches backwards and wraps around the start");
    require(!viewer.search("absent", true) && viewer.message() == "Pattern not found: absent",
            "a missing term says so");

    viewer.begin_prompt(false);
    viewer.prompt_type("midd");
    viewer.prompt_type("lx");
    viewer.prompt_backspace();
    require(viewer.prompting() && viewer.prompt_text() == "middl", "the prompt edits its text");
    require(viewer.prompt_accept() && viewer.match_line() == std::optional<std::size_t>(3) &&
                !viewer.search_forward() && !viewer.prompting(),
            "? searches backwards for the typed term");
    viewer.begin_prompt(true);
    viewer.prompt_type("x");
    viewer.prompt_cancel();
    require(!viewer.prompting() && viewer.term() == "middl", "Esc keeps the last search");

    viewer.end();
    require(viewer.next_error(true) && viewer.match_line() == std::optional<std::size_t>(2),
            "e from the end wraps to the first error line");
    require(viewer.next_error(true) && viewer.match_line() == std::optional<std::size_t>(5),
            "e finds the next error line");
    require(viewer.next_error(false) && viewer.match_line() == std::optional<std::size_t>(2),
            "E finds the previous error line");
}

/// @brief Checks that a log of tens of MB is indexed and searched without reading it per frame.
/// @param directory Scratch directory.
/// @throws std::runtime_error If a check fails or it takes far too long.
void test_large_log(const fs::path &directory)
{
    const fs::path log = directory / "large.log";
    {
        std::ofstream output(log, std::ios::binary);
        const std::string filler(90, 'c');
        for (std::size_t line = 0; line < 400000; ++line)
        {
            output << "gcc -O2 " << filler << ' ' << line << '\n';
        }
        output << "x.c:9:1: error: the needle\n";
    }
    const auto started = std::chrono::steady_clock::now();
    LogViewer viewer;
    viewer.open(log);
    viewer.set_rows(40);
    require(viewer.line_count() == 400001, "a large log is indexed");
    viewer.home();
    require(viewer.next_error(true) && viewer.match_line() == std::optional<std::size_t>(400000),
            "an error at the end of a large log is found");
    require(viewer.visible_lines().size() == 40, "a window of a large log is read");
    const auto seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    require(seconds < kLargeLogSeconds, "indexing and searching 40 MB take seconds, not minutes");
}
} // namespace

/// @brief Runs the log viewer tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path directory = scratch_directory();
    cases.run("index", [&] { test_index(directory); });
    cases.run("matching", test_matching);
    cases.run("follow", [&] { test_follow(directory); });
    cases.run("search", [&] { test_search(directory); });
    cases.run("large_log", [&] { test_large_log(directory); });
    fs::remove_all(directory);
    return cases.finish();
}
