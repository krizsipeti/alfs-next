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

/// @brief `OptionSpec::config_key` of `[distro] jobs`.
inline constexpr std::string_view kJobsKey = "distro.jobs";

/// @brief `OptionSpec::config_key` of `[build] cache_dir` (build and add `--cache-dir`).
inline constexpr std::string_view kCacheDirKey = "build.cache_dir";

/// @brief `OptionSpec::config_key` of `[build] adaptive_jobs` (shown only when enabled).
inline constexpr std::string_view kAdaptiveJobsKey = "build.adaptive_jobs";

/// @brief `OptionSpec::config_key` of `[build] memory_reserve_mb`.
inline constexpr std::string_view kMemoryReserveKey = "build.memory_reserve_mb";

/// @brief `OptionSpec::config_key` of `[build] build_tree_placement`.
inline constexpr std::string_view kBuildTreeKey = "build.build_tree_placement";

/// @brief `OptionSpec::config_key` of `[build] build_tree_dir`.
inline constexpr std::string_view kBuildTreeDirKey = "build.build_tree_dir";

/// @brief `OptionSpec::config_key` of `[build] test_level`.
inline constexpr std::string_view kTestLevelKey = "build.test_level";

/// @brief `OptionSpec::config_key` of `[build] source_cache_dir`.
inline constexpr std::string_view kSourceCacheKey = "build.source_cache_dir";

/// @brief `OptionSpec::config_key` of `[build] package_format` (no default while it is `none`).
inline constexpr std::string_view kPackageFormatKey = "build.package_format";

/// @brief `OptionSpec::config_key` of `[build] package_dir`.
inline constexpr std::string_view kPackageDirKey = "build.package_dir";

/// @brief `OptionSpec::config_key` of `[build] track_method`.
inline constexpr std::string_view kTrackMethodKey = "build.track_method";

/// @brief `OptionSpec::config_key` prefix of the `[image]` settings: `image.output`,
///        `image.format`, `image.boot_mode`, `image.size`, `image.esp_size_mb`, and
///        `image.kernel_cmdline`.
inline constexpr std::string_view kImageKeyPrefix = "image.";

/// @brief `OptionSpec::picker` of an option that names a node of the build plan.
inline constexpr std::string_view kPlanNodePicker = "plan-node";

/// @brief `OptionSpec::picker` of an option that names a package of the target's installed
///        database (read from the form's `--rootfs`).
inline constexpr std::string_view kInstalledPackagePicker = "installed-package";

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

/// @brief Describes `build`.
/// @return Static description; common options: plan, rootfs, jobs, test-level, resume,
///         break-at, offline, verbose.
/// @throws None.
[[nodiscard]] const CommandSpec &build_command_spec();

/// @brief Describes `alfs-builder status`.
/// @return Static description; common options: plan, rootfs, logs, test-level.
/// @throws None.
[[nodiscard]] const CommandSpec &status_command_spec();

/// @brief Describes `alfs-builder report`.
/// @return Static description; common options: plan, rootfs, logs.
/// @throws None.
[[nodiscard]] const CommandSpec &report_command_spec();

/// @brief Describes `alfs-builder kernel-options`.
/// @return Static description; common options: plan, fragment.
/// @throws None.
[[nodiscard]] const CommandSpec &kernel_options_command_spec();

/// @brief Describes `alfs-builder prefetch`.
/// @return Static description; common options: plan, rootfs, sources, source-cache-dir, jobs,
///         verify-only. The deprecated `--cache-dir` alias is registered by the CLI only.
/// @throws None.
[[nodiscard]] const CommandSpec &prefetch_command_spec();

/// @brief Describes `alfs-builder image`.
/// @return Static description; common options: plan, rootfs, output, format, boot, dry-run.
/// @throws None.
[[nodiscard]] const CommandSpec &image_command_spec();

/// @brief Describes `alfs-builder pack`.
/// @return Static description; common options: plan, rootfs, format, out.
/// @throws None.
[[nodiscard]] const CommandSpec &pack_command_spec();

/// @brief Describes `alfs-builder deploy`.
/// @return Static description; common options: rootfs, to, delete, dry-run.
/// @throws None.
[[nodiscard]] const CommandSpec &deploy_command_spec();

/// @brief Describes `alfs-builder installed`.
/// @return Static description; common options: rootfs, explicit-only, upgradable.
/// @throws None.
[[nodiscard]] const CommandSpec &installed_command_spec();

/// @brief Describes `alfs-builder files`.
/// @return Static description; common options: node_id (positional), rootfs.
/// @throws None.
[[nodiscard]] const CommandSpec &files_command_spec();

/// @brief Describes `alfs-builder owner`.
/// @return Static description; common options: path (positional), rootfs.
/// @throws None.
[[nodiscard]] const CommandSpec &owner_command_spec();

/// @brief Describes `alfs-builder add`.
/// @return Static description; common options: packages, rootfs, live, jobs, test-level,
///         reinstall, dry-run, offline, register, base, no-deps. Previewed with `--dry-run`.
/// @throws None.
[[nodiscard]] const CommandSpec &add_command_spec();

/// @brief Describes `alfs-builder remove`.
/// @return Static description; common options: packages, rootfs, live, recursive, autoremove,
///         force, dry-run. Previewed with `--dry-run`.
/// @throws None.
[[nodiscard]] const CommandSpec &remove_command_spec();

/// @brief Describes `alfs-builder custom-add`.
/// @return Static description; common options: url (positional, required), id, build,
///         dry-run.
/// @throws None.
[[nodiscard]] const CommandSpec &custom_add_command_spec();

/// @brief Describes `alfs-builder custom-update`.
/// @return Static description; common options: packages (positional), check.
/// @throws None.
[[nodiscard]] const CommandSpec &custom_update_command_spec();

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
/// @details Known keys: `config_file` (the path of the menu's `distro.toml`),
/// `distro.profile:base` (`lfs` or `mlfs`, the profile's base book), the
/// `build.*` keys above, and the `image.*` keys (`kImageKeyPrefix`).
///
/// @param option Option description.
/// @param config Loaded configuration.
/// @param config_path Path of the loaded `distro.toml`.
/// @return The default as option text, or nothing when the option has no or an unknown key.
/// @throws None.
[[nodiscard]] std::optional<std::string> config_option_default(const OptionSpec &option,
                                                               const DistroConfig &config,
                                                               const std::string &config_path);

/// @brief Names the `distro.toml` setting an option's default can be saved to.
/// @details Writable keys are `[distro] jobs` (`distro.jobs`), the `[build]` ones
/// (`build.test_level`, `build.source_cache_dir`, `build.package_format`, `build.package_dir`,
/// `build.track_method`) and the
/// `[image]` ones; `config_file` and the profile's base book are not.
/// @param config_key `OptionSpec::config_key`.
/// @return `[distro] jobs`, `[build] test_level`, and so on, or nothing for a key that cannot
///         be written (the other `[build]` keys show their value but are not saved back).
/// @throws None.
[[nodiscard]] std::optional<std::string> config_setting_label(std::string_view config_key);

} // namespace alfs::core
