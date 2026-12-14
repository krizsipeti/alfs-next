#pragma once

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief `OptionSpec::config_key` of an option whose default is the menu's own `distro.toml`.
inline constexpr std::string_view kConfigFileKey = "config_file";

/// @brief Directory `plan` writes and `build` reads by default.
inline constexpr std::string_view kDefaultPlanDirectory = "build-plan";

/// @brief `OptionSpec::config_key` of an option whose default is the profile's base book.
inline constexpr std::string_view kBaseBookKey = "distro.profile:base";

/// @brief Describes `alfs-builder doctor`.
/// @return Options of `doctor`.
/// @throws None.
[[nodiscard]] const CommandSpec &doctor_command_spec();

/// @brief Describes `alfs-builder fetch`.
/// @return Options of `fetch`.
/// @throws None.
[[nodiscard]] const CommandSpec &fetch_command_spec();

/// @brief Describes `alfs-builder check`.
/// @return Options of `check`.
/// @throws None.
[[nodiscard]] const CommandSpec &check_command_spec();

/// @brief Describes `alfs-builder plan`.
/// @return Options of `plan`.
/// @throws None.
[[nodiscard]] const CommandSpec &plan_command_spec();

/// @brief Lists the subcommands described by a `CommandSpec`, in menu order.
/// @return Pointers to the static descriptions; never null.
/// @throws None.
[[nodiscard]] std::vector<const CommandSpec *> command_catalog();

/// @brief Finds a described subcommand by name.
/// @param name Subcommand name.
/// @return The description, or null when @p name has none.
/// @throws None.
[[nodiscard]] const CommandSpec *find_command_spec(std::string_view name);

/// @brief Returns the default an option takes from the loaded configuration.
///
/// @details Known keys: `config_file` (the path of the menu's `distro.toml`)
/// and `distro.profile:base` (`lfs` or `mlfs`, the profile's base book).
///
/// @param option Option description.
/// @param config Loaded configuration.
/// @param config_path Path of the loaded `distro.toml`.
/// @return The default as option text, or nothing when the option has no or an unknown key.
/// @throws None.
[[nodiscard]] std::optional<std::string> config_option_default(const OptionSpec &option,
                                                               const DistroConfig &config,
                                                               const std::string &config_path);

} // namespace alfs::core
