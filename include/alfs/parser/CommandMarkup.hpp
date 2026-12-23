#pragma once

#include "alfs/core/BuildStep.hpp"

#include <pugixml.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

/// @brief Reads the DocBook markup around a book command: placeholders,
///        screen roles, and what a configuration command needs to run.
namespace alfs::parser::command_markup
{
/// @brief Configuration values the loader substitutes for book placeholders.
struct PlaceholderValues
{
    /// @brief Configured paper size; "A4" when empty.
    std::string paper_size;
    /// @brief Configured locale such as `hu_HU.UTF-8@euro`; empty when unknown.
    std::string locale;
    /// @brief User values of placeholders keyed by every spelling written as
    ///        `<name>` (from `[replaceables]` and `rules/placeholders.toml`);
    ///        they win over the built-in values.
    std::map<std::string, std::string> replaceables;
};

/// @brief Expands a DocBook `<replaceable>` text into a shell value.
///
/// @details A placeholder written in double quotes (`"<layout list>"`) keeps
/// its quotes around the value.
///
/// @param raw_inner Raw text inside `<replaceable>...</replaceable>`.
/// @param values Configured paper size, locale, and user values.
/// @return Known value, the default text, or the bare placeholder name.
/// @throws None.
[[nodiscard]] std::string expand_replaceable_placeholder(std::string_view raw_inner,
                                                         const PlaceholderValues &values);

/// @brief Lists the placeholders of a command that ask the user for a value.
///
/// @details Text written as `<name>` (also in double quotes, and `username`)
/// asks the reader for a value. In a configuration section even an
/// unbracketed default (an interface such as `wlan0`, a theme name) is the
/// reader's choice for their machine, so it counts as well. Values the
/// loader knows without the user (paper size, locale parts, `<PREFIX>`,
/// job count) do not count; a password does, although it defaults to
/// `alfs-default`, so the menu can offer to change it. User values are not
/// looked at.
///
/// @param userinput `<userinput>` element of a command.
/// @param init_system Active init system filter.
/// @param values Configured paper size and locale.
/// @param configuration True for a command of a configuration section.
/// @return Placeholder names written as `<name>`, in document order, without repeats.
/// @throws None.
[[nodiscard]] std::vector<std::string> user_placeholders(const pugi::xml_node &userinput,
                                                         const std::string &init_system,
                                                         const PlaceholderValues &values,
                                                         bool configuration);

/// @brief Lists the placeholders of a command that still have no value.
///
/// @details The user_placeholders() that `values.replaceables` does not fill,
/// except passwords, which always have the `alfs-default` default.
///
/// @param userinput `<userinput>` element of a command.
/// @param init_system Active init system filter.
/// @param values Configured paper size, locale, and user values.
/// @param configuration True for a command of a configuration section.
/// @return Placeholder names written as `<name>`, in document order, without repeats.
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

/// @brief Tells whether a command asks for a password on the terminal.
///
/// @details `kdb5_util create` and `kdb5_util stash` read the Kerberos
/// master key from the terminal unless `-P` gives it; in a build they would
/// wait for input forever.
///
/// @param command Rendered command block.
/// @return True when a command line (outside here-document bodies) prompts for a password.
/// @throws None.
[[nodiscard]] bool prompts_for_password(std::string_view command);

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

/// @brief Lets an account removal run again once the account is gone, and in a rootless build.
///
/// @details `userdel` fails for an account that does not exist, so a page
/// that runs again on a finished system (the LFS "Cleaning up" page, after a
/// rebuilt earlier package) would fail there. A plain `userdel [flags] <name>`
/// becomes `if id -u <name> >/dev/null 2>&1; then userdel [flags] <name>; fi`.
/// A removal of the home directory (`-r`, `--remove`) also gets `--force`
/// unless a flag already forces it: in a rootless build every file belongs to
/// the build user (the ownership recorder only notes the owners), so
/// `userdel -r` would refuse the home as not owned by the account and exit
/// with 12. Real root removes the account's own home either way. Anything
/// else is returned unchanged: other commands, a `userdel` whose options take
/// an argument (`-R <dir>` reads another root), and a command with more shell
/// syntax than plain words.
///
/// @param command Rendered command block.
/// @return The guarded command, or `command` as it is.
/// @throws None.
[[nodiscard]] std::string guard_account_removal(std::string_view command);

/// @brief Lets a copy or move overwrite its destination without asking.
///
/// @details The LFS and MLFS kernel pages install the kernel with `cp -iv`.
/// `-i` asks before overwriting, and a build has no one to answer: the
/// question reads end of file, so once the kernel is rebuilt on a finished
/// system, `cp` keeps the old file and exits with 1. A plain `cp` or `mv`
/// loses the `i` of its groups of short options (`cp -iv` becomes `cp -v`, a
/// lone `-i` goes away); a first build, where the destination does not exist
/// yet, copies as before. Anything else is returned unchanged: other
/// commands, a group with an option that takes a value (`-S`, `-t`), the
/// words after `--`, and a command with more shell syntax than plain words.
///
/// @param command Rendered command block.
/// @return The command without the overwrite question, or `command` as it is.
/// @throws None.
[[nodiscard]] std::string drop_overwrite_prompt(std::string_view command);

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

} // namespace alfs::parser::command_markup
