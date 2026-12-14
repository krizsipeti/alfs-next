#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <vector>

/// @file
/// @brief Text lines of the Commands tab's summary view and their scrolling (FTXUI-free).

namespace alfs::tui
{

/// @brief Lays out a `summary` event as text lines.
/// @param event `summary` event.
/// @return Title, a blank line, `  label: value` per item, a blank line, `Warnings (n)`, and
///         `  n. warning` per warning.
/// @throws None.
[[nodiscard]] std::vector<std::string> summary_lines(const nlohmann::json &event);

/// @brief Wraps summary lines to the view's width.
/// @param lines Lines from `summary_lines`.
/// @param width Columns of the view; one is kept for the leading space of every row.
/// @return Rows; a wrapped line keeps its indentation.
/// @throws None.
[[nodiscard]] std::vector<std::string> wrap_summary_lines(const std::vector<std::string> &lines,
                                                          int width);

/// @brief Limits a scroll offset so the last page stays full.
/// @param scroll Requested first row.
/// @param total Number of rows.
/// @param shown Rows the view shows.
/// @return First row, at most `total - shown`.
/// @throws None.
[[nodiscard]] std::size_t clamp_scroll(std::size_t scroll, std::size_t total, std::size_t shown);

/// @brief Describes the rows a scrolled view shows.
/// @param first First row shown.
/// @param shown Rows the view shows.
/// @param total Number of rows.
/// @return `rows 14-26 of 47`, or empty when every row is shown.
/// @throws None.
[[nodiscard]] std::string scroll_position(std::size_t first, std::size_t shown, std::size_t total);

} // namespace alfs::tui
