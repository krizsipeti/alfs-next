#include "LogViewerView.hpp"

#include <ftxui/component/mouse.hpp>
#include <ftxui/screen/color.hpp>

#include <algorithm>
#include <cstddef>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Lines moved by one turn of the mouse wheel.
constexpr long kWheelLines = 3;

/// @brief Renders one log line with its search matches highlighted.
/// @param line Sanitized line.
/// @param term Search term, or empty.
/// @param current Whether this is the line of the last match or error.
/// @return Line element.
/// @throws None.
Element render_line(const std::string &line, const std::string &term, bool current)
{
    Elements parts = {text(current ? ">" : " ") | color(Color::Yellow) | bold};
    std::size_t done = 0;
    for (const auto &[start, length] : find_term(line, term))
    {
        parts.push_back(text(line.substr(done, start - done)));
        parts.push_back(text(line.substr(start, length)) | bgcolor(Color::Yellow) |
                        color(Color::Black));
        done = start + length;
    }
    parts.push_back(text(line.substr(done)));
    // xframe clips a row wider than the pane instead of letting hbox shrink every piece.
    Element row = hbox(std::move(parts)) | xframe;
    if (is_error_line(line))
    {
        row = row | color(Color::RedLight);
    }
    return current ? row | bold : row;
}

/// @brief Renders the status row of a log view.
/// @param viewer View.
/// @return Status row.
/// @throws None.
Element render_status(const LogViewer &viewer)
{
    if (viewer.prompting())
    {
        return hbox({text(viewer.search_forward() ? " /" : " ?") | bold, text(viewer.prompt_text()),
                     text(" ") | inverted, filler(), text("Enter search  Esc cancel ") | dim});
    }
    const std::size_t total = viewer.line_count();
    const std::size_t first = total == 0 ? 0 : viewer.top() + 1;
    const std::size_t last = std::min(total, viewer.top() + viewer.rows());
    std::string position = " lines " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                           std::to_string(total);
    if (const std::optional<std::size_t> match = viewer.match_line())
    {
        position += "  at line " + std::to_string(*match + 1);
    }
    Elements parts = {text(position)};
    if (viewer.following())
    {
        parts.push_back(text("  FOLLOW") | color(Color::GreenLight) | bold);
    }
    if (!viewer.message().empty())
    {
        parts.push_back(text("  " + viewer.message()) | color(kMcLightCyan));
    }
    if (!viewer.term().empty())
    {
        parts.push_back(
            text(std::string("  ") + (viewer.search_forward() ? "/" : "?") + viewer.term()) |
            color(Color::Yellow));
    }
    // A narrow pane cuts the row at its right end instead of shrinking every piece.
    return hbox(std::move(parts)) | xframe | dim;
}

/// @brief Handles a key while the search prompt is open.
/// @param viewer View with an open prompt.
/// @param event Event.
/// @return Always true: the prompt takes every key.
/// @throws None.
bool handle_prompt_event(LogViewer &viewer, const Event &event)
{
    if (event == Event::Return)
    {
        static_cast<void>(viewer.prompt_accept());
    }
    else if (event == Event::Escape)
    {
        viewer.prompt_cancel();
    }
    else if (event == Event::Backspace)
    {
        viewer.prompt_backspace();
    }
    else if (event.is_character())
    {
        viewer.prompt_type(event.character());
    }
    return true;
}
} // namespace

Element render_log_viewer(LogViewer &viewer, int height, const std::string &title, bool focused)
{
    const auto rows = static_cast<std::size_t>(std::max(1, height - 2));
    viewer.set_rows(rows);
    static_cast<void>(viewer.refresh());
    Element heading = text(" " + title) | bold;
    heading = focused ? heading | color(Color::Black) | bgcolor(kMcLightCyan)
                      : heading | color(kMcLightCyan);
    Elements lines = {heading};
    const std::optional<std::size_t> match = viewer.match_line();
    std::size_t number = viewer.top();
    for (const std::string &line : viewer.visible_lines())
    {
        lines.push_back(render_line(line, viewer.term(), match && *match == number));
        ++number;
    }
    if (viewer.line_count() == 0)
    {
        lines.push_back(text(" (empty or not written yet)") | dim);
    }
    lines.push_back(filler());
    lines.push_back(render_status(viewer));
    return vbox(std::move(lines));
}

bool handle_log_viewer_event(LogViewer &viewer, const Event &event)
{
    if (viewer.prompting())
    {
        return handle_prompt_event(viewer, event);
    }
    if (event.is_mouse())
    {
        Event copy = event; // Event::mouse() is not const
        const Mouse::Button button = copy.mouse().button;
        if (button != Mouse::WheelUp && button != Mouse::WheelDown)
        {
            return false;
        }
        viewer.scroll(button == Mouse::WheelUp ? -kWheelLines : kWheelLines);
        return true;
    }
    if (event == Event::ArrowUp || event == Event::Character('k'))
        viewer.scroll(-1);
    else if (event == Event::ArrowDown || event == Event::Character('j'))
        viewer.scroll(1);
    else if (event == Event::PageUp || event == Event::PageDown)
        viewer.page(event == Event::PageDown);
    else if (event == Event::Home || event == Event::Character('g'))
        viewer.home();
    else if (event == Event::End || event == Event::Character('G'))
        viewer.end();
    else if (event == Event::Character('/') || event == Event::Character('?'))
        viewer.begin_prompt(event == Event::Character('/'));
    else if (event == Event::Character('n') || event == Event::Character('N'))
        static_cast<void>(viewer.repeat_search(event == Event::Character('N')));
    else if (event == Event::Character('e') || event == Event::Character('E'))
        static_cast<void>(viewer.next_error(event == Event::Character('e')));
    else
        return false;
    return true;
}

std::vector<std::pair<std::string, std::string>> log_viewer_key_hints(const LogViewer &viewer)
{
    if (viewer.prompting())
    {
        return {{"Enter", "Search"}, {"Esc", "Cancel"}};
    }
    return {{"Up/Down/PgUp/PgDn", "Scroll"},
            {"Home/End", "Top/Follow"},
            {"/ ?", "Search"},
            {"n/N", "Match"},
            {"e/E", "Error"}};
}

} // namespace alfs::tui
