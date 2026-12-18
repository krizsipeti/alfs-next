#include "alfs/tui/ScrollWindow.hpp"
#include "alfs/tui/SummaryView.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
/// @brief Throws a readable error when a test condition fails.
/// @param condition Condition being checked.
/// @param message Error description.
/// @throws std::runtime_error If the condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

/// @brief Checks the form window: it fits, scrolls minimally, keeps the focus visible, and fills.
/// @throws std::runtime_error If a position is wrong.
void test_scroll_window()
{
    using alfs::tui::scroll_window_first;
    using alfs::tui::scroll_window_rows;
    require(scroll_window_first(5, 10, 12, 9) == 0 && scroll_window_rows(0, 10, 12) == 10,
            "lines that fit are all shown");
    // 40 lines, 10 rows: the top window shows 9 lines and "▼ 31 more".
    require(scroll_window_rows(0, 40, 10) == 9, "a bottom marker takes a row");
    require(scroll_window_rows(5, 40, 10) == 8, "both markers take a row each");
    require(scroll_window_first(0, 40, 10, 8) == 0, "the top stays while the focus fits");
    const std::size_t first = scroll_window_first(0, 40, 10, 9);
    require(first > 0 && 9 < first + scroll_window_rows(first, 40, 10),
            "moving past the bottom scrolls just enough");
    require(scroll_window_first(first, 40, 10, first) == first, "a visible focus does not move");
    require(scroll_window_first(20, 40, 10, 3) == 3, "moving up shows the focused line first");
    const std::size_t last = scroll_window_first(0, 40, 10, 39);
    require(last + scroll_window_rows(last, 40, 10) == 40 && last == 31,
            "the last line is reachable and the window ends at it");
    require(scroll_window_first(39, 40, 10, 39) == 31, "no empty rows at the end");
    for (std::size_t focus = 0; focus < 40; ++focus)
    {
        const std::size_t top = scroll_window_first(focus == 0 ? 0 : focus - 1, 40, 10, focus);
        require(focus >= top && focus < top + scroll_window_rows(top, 40, 10),
                "line " + std::to_string(focus) + " is visible");
    }
}

/// @brief Checks the summary layout, the wrapping of long warnings, and the scroll limits.
/// @throws std::runtime_error If a row is wrong.
void test_summary_view()
{
    nlohmann::json event = {{"event", "summary"},
                            {"title", "Verified"},
                            {"items", {{{"label", "Failed"}, {"value", "30"}}}},
                            {"warnings", nlohmann::json::array()}};
    for (int index = 0; index < 30; ++index)
    {
        event["warnings"].push_back("Failed: src-" + std::to_string(index) + ".tar");
    }
    event["warnings"].push_back(std::string(70, 'x') + " end-of-a-long-warning");
    const std::vector<std::string> lines = alfs::tui::summary_lines(event);
    require(lines.size() == 2 + 1 + 2 + 31 && lines[2] == "  Failed: 30" &&
                lines[4] == "Warnings (31)" && lines[5] == "  1. Failed: src-0.tar",
            "summary lines");
    const int width = 40;
    const std::vector<std::string> rows = alfs::tui::wrap_summary_lines(lines, width);
    std::string joined;
    for (const std::string &row : rows)
    {
        require(static_cast<int>(row.size()) <= width - 1, "a row leaves room for its space");
        joined += row;
    }
    require(joined.find("end-of-a-long-warning") != std::string::npos, "no text is lost");
    require(alfs::tui::clamp_scroll(1000, rows.size(), 13) == rows.size() - 13 &&
                alfs::tui::clamp_scroll(5, 10, 13) == 0,
            "the last page stays full");
    require(alfs::tui::scroll_position(0, 13, 40) == "rows 1-13 of 40" &&
                alfs::tui::scroll_position(27, 13, 40) == "rows 28-40 of 40" &&
                alfs::tui::scroll_position(0, 13, 10).empty(),
            "position text");
}

/// @brief Checks that mistyped members of a summary event or history record are ignored.
/// @throws std::runtime_error If a row is wrong.
void test_summary_view_with_mistyped_members()
{
    const nlohmann::json event = {{"event", "summary"},
                                  {"title", 42},
                                  {"items", {{{"label", 7}, {"value", "ok"}}, "not an object"}},
                                  {"warnings", "not a list"}};
    const std::vector<std::string> lines = alfs::tui::summary_lines(event);
    require(lines.size() == 2 + 1 + 2 && lines[0] == "Summary" && lines[2] == "  : ok" &&
                lines[4] == "Warnings (0)",
            "mistyped members fall back to their defaults");
    require(alfs::tui::summary_lines(nlohmann::json("a string")).front() == "Summary",
            "a record that is no object is shown empty");
}
} // namespace

/// @brief Runs the menu layout tests.
/// @return Zero on success, one on failure.
int main()
{
    try
    {
        test_scroll_window();
        test_summary_view();
        test_summary_view_with_mistyped_members();
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Menu layout tests passed\n";
    return 0;
}
