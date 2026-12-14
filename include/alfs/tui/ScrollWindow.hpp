#pragma once

#include <cstddef>

/// @file
/// @brief Position of a scrolling window over a list of lines, with "▲ n more" and "▼ n more"
///        marker lines (FTXUI-free).

namespace alfs::tui
{

/// @brief Returns how many lines a window shows besides its marker lines.
/// @param first First line shown.
/// @param total Number of lines.
/// @param height Rows of the window, markers included.
/// @return Lines shown: all of them when they fit; otherwise the rows left after a top marker
///         (when @p first is not 0) and a bottom marker (when lines remain below); at least 1.
/// @throws None.
[[nodiscard]] std::size_t scroll_window_rows(std::size_t first, std::size_t total,
                                             std::size_t height);

/// @brief Moves the first line of a window just enough to show a line.
///
/// @details The window moves only as far as needed (it does not centre the
/// line), so lines near the top stay in view while the focus is near them,
/// and it never leaves empty rows at the end that lines from above could fill.
///
/// @param previous First line at the previous render.
/// @param total Number of lines.
/// @param height Rows of the window, markers included.
/// @param focus_line Line that must be visible.
/// @return New first line.
/// @throws None.
[[nodiscard]] std::size_t scroll_window_first(std::size_t previous, std::size_t total,
                                              std::size_t height, std::size_t focus_line);

} // namespace alfs::tui
