#pragma once
// Internal to src/tui: FTXUI rendering and keys of an alfs::tui::LogViewer.
#include "alfs/tui/LogViewer.hpp"

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <string>
#include <utility>
#include <vector>

namespace alfs::tui
{

/// @brief Renders a log view: a title row, the text rows, and a status row.
///
/// @details Refreshes the view first, so a growing log is followed. Matches of
/// the search term are highlighted, the line of the last match or error is
/// marked, and error lines are red. The status row shows `lines a-b/n`, `FOLLOW`
/// while following, the search term, and the last note, or the open prompt.
///
/// @param viewer View to render; its rows are set from @p height.
/// @param height Rows available (at least 3 are used).
/// @param title Title, usually the file name.
/// @param focused Whether the view has the keyboard (brighter title).
/// @return Log view element.
/// @throws None.
ftxui::Element render_log_viewer(LogViewer &viewer, int height, const std::string &title,
                                 bool focused);

/// @brief Handles a key or a mouse wheel turn in a focused log view.
///
/// @details While the prompt is open it takes every key (Enter searches, Esc
/// cancels). Otherwise: `Up`/`Down` (`k`/`j`), `PgUp`/`PgDn`, `Home` (`g`),
/// `End` (`G`, follows again), `/` and `?` (search), `n`/`N` (next/previous
/// match), `e`/`E` (next/previous error line), and the mouse wheel.
///
/// @param viewer Focused view.
/// @param event Event.
/// @return True when the view used the event.
/// @throws None.
bool handle_log_viewer_event(LogViewer &viewer, const ftxui::Event &event);

/// @brief Returns the key hints of a focused log view.
/// @param viewer View.
/// @return Key and description pairs.
/// @throws None.
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
log_viewer_key_hints(const LogViewer &viewer);

} // namespace alfs::tui
