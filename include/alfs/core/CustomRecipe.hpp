#pragma once

#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief One `[[package]]` entry of the custom packages file (`[books].custom_file`).
struct CustomRecipe
{
    /// @brief Package ID; the plan node is `custom:<id>`.
    std::string id;
    /// @brief Display name; the ID when the entry has none.
    std::string name;
    /// @brief Version as written; for a tracked package (with @ref source) a pinned release.
    std::string version;
    /// @brief Execution context of the build commands.
    ExecContext context = ExecContext::ChrootRoot;
    /// @brief Menu path of the package; `Custom` when the entry has none.
    std::vector<std::string> menu_path;
    /// @brief Required dependencies, as package references.
    std::vector<std::string> required;
    /// @brief Recommended dependencies.
    std::vector<std::string> recommended;
    /// @brief Optional dependencies.
    std::vector<std::string> optional;
    /// @brief Run-time dependencies.
    std::vector<std::string> runtime;
    /// @brief Estimated build time in SBU.
    double estimated_sbu = 0.0;
    /// @brief Estimated installed size in megabytes.
    double estimated_disk_mb = 0.0;
    /// @brief Files of `[[package.artifacts]]` (sources and patches written in the recipe).
    std::vector<SourceArtifact> artifacts;
    /// @brief Build commands, run in the extracted source tree; empty when @ref build is set.
    std::vector<std::string> commands;
    /// @brief `build` and its keys: the template that writes the build commands; no value
    ///        for a recipe with @ref commands.
    std::optional<CustomBuild> build;
    /// @brief `[package.source]`: where `custom-update` finds the releases; no value for a
    ///        package whose sources the recipe lists itself.
    std::optional<CustomSource> source;
};

/// @brief Reads the recipes of a custom packages file.
///
/// @details Every `[[package]]` entry needs a valid `id` (is_valid_custom_package_id())
/// and either a non-empty `commands` array or a `build` template (with its optional
/// `configure_args`, `pre_commands`, and `post_commands`, and a chroot context);
/// `context` is `chroot_root` (default), `chroot_unprivileged`, or `host_cross_user`.
/// A `[package.source]` table makes the package tracked: its source file and version
/// come from the lock that `custom-update` writes (custom_lock_path()), and an entry
/// `version` pins that release. The keys of an entry and of its source table are
/// checked, so a misspelled setting is an error rather than a silently different build.
///
/// @param path Custom packages file.
/// @return The recipes in file order; empty when the file has no `[[package]]` entries.
/// @throws std::runtime_error If the file is missing or not valid TOML, or an entry is invalid.
[[nodiscard]] std::vector<CustomRecipe> read_custom_recipes(const std::filesystem::path &path);

/// @brief Reads the recipes of a custom packages file's text, as read_custom_recipes() does.
/// @param text Content of the file.
/// @param path Name of the file, for messages.
/// @return The recipes in file order.
/// @throws std::runtime_error If the text is not valid TOML or an entry is invalid.
[[nodiscard]] std::vector<CustomRecipe> parse_custom_recipes(std::string_view text,
                                                             const std::filesystem::path &path);

/// @brief Writes a recipe as a `[[package]]` entry of a custom packages file.
///
/// @details Settings that have their default value are left out; the source is one
/// inline table, `commands` an array with one command per line, and the artifacts
/// `[[package.artifacts]]` tables. The text reads back as the same recipe.
///
/// @param recipe Recipe to write.
/// @param comments Lines written above the entry as `#` comments (a line break in one
///        becomes a space).
/// @return The entry, starting with an empty line and ending with a line break.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string format_custom_recipe(const CustomRecipe &recipe,
                                               const std::vector<std::string> &comments);

/// @brief Tells whether a text can be the ID of a custom package.
/// @param id Candidate ID.
/// @return True for letters, digits, `.`, `_`, `+`, and `-`, starting with a letter or digit.
/// @throws None.
[[nodiscard]] bool is_valid_custom_package_id(std::string_view id);

/// @brief Returns the lock file that records the resolved releases of a custom packages file.
/// @param custom_file Custom packages file, such as `custom-packages.toml`.
/// @return The same path with the extension `.lock` (`custom-packages.lock`).
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::filesystem::path custom_lock_path(const std::filesystem::path &custom_file);

/// @brief Returns the source table of a tracked recipe.
/// @param recipe Recipe with a `[package.source]` table.
/// @return The source settings.
/// @throws std::invalid_argument If the recipe has no source table.
[[nodiscard]] const CustomSource &tracked_source(const CustomRecipe &recipe);

/// @brief Returns the names a release tag or file of a recipe may start with.
/// @param recipe Recipe of a tracked package.
/// @return The ID, the name, and the repository or project name, each once.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::string> custom_package_names(const CustomRecipe &recipe);

} // namespace alfs::core
