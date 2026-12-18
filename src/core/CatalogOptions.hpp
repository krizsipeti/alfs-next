#pragma once

#include "alfs/core/CommandSpec.hpp"

#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief Builders of the option descriptions the command catalog files share.

namespace alfs::core::catalog_detail
{
/// @brief Describes the `-c,--config` option shared by commands that read `distro.toml`.
/// @param help Help text of the option.
/// @return Advanced Path option defaulting to the menu's configuration file.
/// @throws None.
[[nodiscard]] OptionSpec config_option(std::string help);

/// @brief Describes a Flag option.
/// @param name Long name.
/// @param help Help text.
/// @param advanced Whether the menu folds the option away.
/// @return Flag option.
/// @throws None.
[[nodiscard]] OptionSpec flag_option(std::string name, std::string help, bool advanced = false);

/// @brief Describes a Path option.
/// @param name Long name.
/// @param short_flag Short flag, or `'\0'`.
/// @param default_value Command-line default.
/// @param help Help text.
/// @param advanced Whether the menu folds the option away.
/// @return Path option.
/// @throws None.
[[nodiscard]] OptionSpec path_option(std::string name, char short_flag, std::string default_value,
                                     std::string help, bool advanced);

/// @brief Describes a Choice or Integer option whose menu default comes from `distro.toml`.
/// @param name Long name.
/// @param type `Choice` or `Integer`.
/// @param choices Allowed values of a Choice.
/// @param config_key Setting the menu takes the default from.
/// @param help Help text.
/// @return Common option without a command-line default; the command reads the setting itself.
/// @throws None.
[[nodiscard]] OptionSpec configured_option(std::string name, OptionType type,
                                           std::vector<std::string> choices,
                                           std::string_view config_key, std::string help);

/// @brief Describes the advanced `--package-dir` option of `build` and `add`.
/// @return Path option without a command-line default whose menu default is
///         `[build] package_dir` (`kPackageDirKey`).
/// @throws None.
[[nodiscard]] OptionSpec package_dir_option();

/// @brief Describes the advanced `--source-cache-dir` option of `build`, `add` and `prefetch`.
/// @return Path option without a command-line default whose menu default is
///         `[build] source_cache_dir` (`kSourceCacheKey`); a given value overrides it.
/// @throws None.
[[nodiscard]] OptionSpec source_cache_dir_option();

/// @brief Describes the advanced `--adaptive-jobs` and `--memory-reserve` options of `build`
///        and `add`.
/// @return The flag and the MiB option; both fall back to `[build].adaptive_jobs` and
///         `[build].memory_reserve_mb`.
/// @throws None.
[[nodiscard]] std::vector<OptionSpec> adaptive_jobs_options();

/// @brief Describes build and add `--cache-dir`, defaulting to `[build].cache_dir`.
/// @param help Help text.
/// @return The option.
/// @throws None.
[[nodiscard]] OptionSpec cache_dir_option(std::string help);

/// @brief Describes the advanced `--build-tree` and `--build-tree-dir` options of `build` and
///        `add`.
/// @return The placement choice and the fast disk path; both fall back to
///         `[build].build_tree_placement` and `[build].build_tree_dir`.
/// @throws None.
[[nodiscard]] std::vector<OptionSpec> build_tree_options();

} // namespace alfs::core::catalog_detail
