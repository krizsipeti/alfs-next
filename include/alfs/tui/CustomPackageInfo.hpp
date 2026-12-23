#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief What the menu shows about the upstream of each custom package (FTXUI-free).

namespace alfs::tui
{

/// @brief The upstream state of one custom package recipe.
struct CustomPackageInfo
{
    /// @brief Where releases come from (`github example/hello`, `html https://...`), or
    ///        `none` for a recipe without `[package.source]`.
    std::string source;
    /// @brief The locked release (`2.4.1 (tag v2.4.1), locked 2026-12-23`); empty when the
    ///        recipe is not tracked or not locked for its current settings.
    std::string release;
    /// @brief True for a tracked recipe whose release must be locked first.
    bool needs_update = false;
    /// @brief How it is built: `build = "meson"` or `commands`.
    std::string build;
    /// @brief The dependencies the locked release declares (`pkg-config:glib-2.0`).
    std::vector<std::string> declared;
};

/// @brief The custom package information of one file, by package ID.
struct CustomPackageInfoSet
{
    /// @brief Information by package ID.
    std::map<std::string, CustomPackageInfo> packages;
    /// @brief Why the file or its lock could not be read; empty when they were.
    std::string error;
};

/// @brief Reads a custom packages file and its lock for the menu.
/// @param custom_file The `[books].custom_file`; empty for none.
/// @return The information; a file that cannot be read gives an empty set with the reason.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] CustomPackageInfoSet
load_custom_package_info(const std::filesystem::path &custom_file);

/// @brief Writes the inspector lines of a custom package.
/// @param info The package's information.
/// @return Lines such as `Upstream: github example/hello`, `Locked: 2.4.1 ...`, a hint to run
///         `custom-update` for an unlocked package, the build, and the declared dependencies.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::string> custom_package_info_lines(const CustomPackageInfo &info);

/// @brief Tells whether a successful run of a command changes the packages the menu lists.
/// @param command Subcommand name.
/// @return True for `fetch` (book checkouts), `custom-add`, and `custom-update` (the custom
///         packages file and its lock).
/// @throws None.
[[nodiscard]] bool command_changes_packages(std::string_view command);

} // namespace alfs::tui
