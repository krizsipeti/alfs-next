#pragma once

#include "alfs/tui/CommandForm.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

/// @file
/// @brief "Save as default" of the Commands tab: where each changed option goes (FTXUI-free).
///
/// @details An option whose `config_key` names a writable `distro.toml`
/// setting (`core::config_setting_label`) is saved there; every other option
/// is saved per command in `.alfs-menu/defaults.json` next to the menu's
/// `distro.toml`, which the forms apply on top of their other defaults.

namespace alfs::tui
{

/// @brief Saved option values: command name to option name to value text.
using SavedDefaults = std::map<std::string, std::map<std::string, std::string>>;

/// @brief One option value "Save as default" writes.
struct DefaultChange
{
    /// @brief Option name.
    std::string option;
    /// @brief Value text as the form holds it.
    std::string value;
    /// @brief `OptionSpec::config_key` when it goes to `distro.toml`, otherwise empty.
    std::string config_key;
    /// @brief `[distro] jobs`, or empty for the menu's defaults file.
    std::string setting;
};

/// @brief Lists the options of a form that differ from their defaults, with their destination.
/// @param form Form.
/// @return Changes in option order; empty when nothing differs.
/// @throws None.
[[nodiscard]] std::vector<DefaultChange> plan_default_changes(const CommandForm &form);

/// @brief Loads the saved defaults.
/// @param directory History directory (`run_history_directory`).
/// @return Saved values; none when the file is missing or unreadable.
/// @throws None.
[[nodiscard]] SavedDefaults load_saved_defaults(const std::filesystem::path &directory);

/// @brief Adds the changes that do not go to `distro.toml` to the saved defaults of a command.
/// @details A value equal to the option's command-line default removes the entry.
/// @param saved Saved defaults to update.
/// @param form Form the changes come from.
/// @param changes Changes from `plan_default_changes`.
/// @throws None.
void merge_saved_defaults(SavedDefaults &saved, const CommandForm &form,
                          const std::vector<DefaultChange> &changes);

/// @brief Writes the saved defaults.
/// @details The file is replaced in one durable step (`core::write_file_atomically`).
/// @param directory History directory; created when missing.
/// @param saved Values to write.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
/// @throws std::runtime_error If the file cannot be written; the old file then stays.
void save_saved_defaults(const std::filesystem::path &directory, const SavedDefaults &saved);

} // namespace alfs::tui
