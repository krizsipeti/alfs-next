#include "alfs/tui/ScrollWindow.hpp"

#include <algorithm>

namespace alfs::tui
{

std::size_t scroll_window_rows(std::size_t first, std::size_t total, std::size_t height)
{
    if (total <= height)
    {
        return total;
    }
    std::size_t rows = height - std::min<std::size_t>(height, first > 0 ? 1 : 0);
    if (first + rows < total && rows > 0)
    {
        rows -= 1; // the "▼ n more" line
    }
    return std::max<std::size_t>(rows, 1);
}

std::size_t scroll_window_first(std::size_t previous, std::size_t total, std::size_t height,
                                std::size_t focus_line)
{
    if (total <= height)
    {
        return 0;
    }
    focus_line = std::min(focus_line, total - 1);
    std::size_t first = std::min(previous, total - 1);
    first = std::min(first, focus_line);
    while (focus_line >= first + scroll_window_rows(first, total, height))
    {
        ++first;
    }
    while (first > 0 && first - 1 + scroll_window_rows(first - 1, total, height) >= total)
    {
        --first;
    }
    return first;
}

} // namespace alfs::tui
