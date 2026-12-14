#pragma once

#include "alfs/core/BuildStep.hpp"

#include <pugixml.hpp>

#include <string>
#include <string_view>
#include <vector>

/// @brief Reads the DocBook markup around a book command: placeholders,
///        screen roles, and what a configuration command needs to run.
namespace alfs::parser::CommandMarkup
{
/// @brief Configuration values the loader substitutes for book placeholders.
struct PlaceholderValues
{
    /// @brief Configured paper size; "A4" when empty.
    std::string paper_size;
    /// @brief Configured locale such as `hu_HU.UTF-8@euro`; empty when unknown.
    std::string locale;
};

/// @brief Expands a DocBook `<replaceable>` text into a shell value.
///
/// @param raw_inner Raw text inside `<replaceable>...</replaceable>`.
/// @param values Configured paper size and locale.
/// @return Known value, the default text, or the bare placeholder name.
/// @throws None.
[[nodiscard]] std::string expand_replaceable_placeholder(std::string_view raw_inner,
                                                         const PlaceholderValues &values);

/// @brief Lists the placeholders of a command that only the user can fill in.
///
/// @details Text written as `<name>` (and `username`) asks the reader for a
/// value. In a configuration section even an unbracketed default (an
/// interface such as `wlan0`, a theme name) is the reader's choice for
/// their machine, so it counts as well. Known values (paper size, locale
/// parts, `<PREFIX>`, job count, passwords) are filled in instead.
///
/// @param userinput `<userinput>` element of a command.
/// @param init_system Active init system filter.
/// @param values Configured paper size and locale.
/// @param configuration True for a command of a configuration section.
/// @return Placeholder names written as `<name>`, in document order.
/// @throws None.
[[nodiscard]] std::vector<std::string> unresolved_placeholders(const pugi::xml_node &userinput,
                                                               const std::string &init_system,
                                                               const PlaceholderValues &values,
                                                               bool configuration);

/// @brief Tells whether a configuration command only works on the running system.
///
/// @details Starting or querying services, display and network probes,
/// database clients, and background daemons cannot run in the build
/// sandbox. `systemctl enable` and similar unit-file changes work offline.
///
/// @param command Rendered command block.
/// @return True when a command line (outside here-document bodies) needs a booted system.
/// @throws None.
[[nodiscard]] bool needs_running_system(std::string_view command);

/// @brief Tells whether a configuration command writes a user's home directory.
///
/// @param command Rendered command block.
/// @return True when a command line (not a here-document body) uses `~/` or `$HOME`.
/// @throws None.
[[nodiscard]] bool writes_user_home(std::string_view command);

/// @brief Tells whether a command installs a boot script or unit from the shared tarball.
///
/// @param command Rendered command block.
/// @return True for a `make install-*` command line.
/// @throws None.
[[nodiscard]] bool installs_init_unit(std::string_view command);

/// @brief Tells whether a `<screen>` command is never part of a build.
///
/// @details `role="nodump"` (on the screen or its userinput; SLFS also spells
/// it `remap="nodump"`) marks text for the reader; `remap="doc"` builds
/// optional documentation that needs extra tools (doxygen, texlive).
///
/// @param userinput `<userinput>` element of the command.
/// @return True when the command is skipped.
/// @throws None.
[[nodiscard]] bool skips_screen(const pugi::xml_node &userinput);

/// @brief Returns the build role of a command from its userinput or screen markup.
///
/// @param userinput `<userinput>` element of the command.
/// @return Command role (screen-level `remap="test"` or `role="test"` make a test).
/// @throws None.
[[nodiscard]] core::CommandRole screen_command_role(const pugi::xml_node &userinput);

} // namespace alfs::parser::CommandMarkup
