#pragma once

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/DependencyMatch.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/SourceFetch.hpp"
#include "alfs/runner/SourceInspection.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief Helpers shared by `custom-add` and `custom-update`.

namespace alfs::cli
{

/// @brief Characters of a SHA-256 shown in messages.
inline constexpr std::size_t kShortDigest = 12;

/// @brief Returns the custom packages file a command works on.
/// @param options Parsed options with `--file`.
/// @param config Loaded configuration.
/// @return `--file`, else `[books].custom_file`.
/// @throws std::runtime_error If neither names a file.
[[nodiscard]] std::filesystem::path custom_packages_file(const core::OptionValues &options,
                                                         const core::DistroConfig &config);

/// @brief Returns the directory that also receives downloaded releases.
/// @param options Parsed options with `--source-cache-dir`.
/// @param config Loaded configuration.
/// @return `--source-cache-dir`, else `[build].source_cache_dir`; empty for none.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::filesystem::path custom_source_cache(const core::OptionValues &options,
                                                        const core::DistroConfig &config);

/// @brief Returns the download settings of the custom package commands.
/// @param config Loaded configuration (`[mirrors]`, `[build].download_retries`, and
///        `download_timeout`).
/// @return The settings; a stop request (`build_stop_requested`) ends a download.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] runner::SourceFetchOptions custom_fetch_options(const core::DistroConfig &config);

/// @brief Builds the download hooks that print `[CUSTOM]` lines.
/// @return Hooks printing the attempts and messages.
/// @throws None.
[[nodiscard]] runner::SourceFetchHooks custom_fetch_hooks();

/// @brief Describes a locked release for messages.
/// @param release Release recorded in the lock.
/// @return `<version>, SHA-256 <12 digits> (upstream md5 checked)` or `(computed here)`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string locked_release_detail(const core::CustomRelease &release);

/// @brief Rules file of the dependency names that build files use.
inline constexpr std::string_view kDependencyNamesPath = "rules/dependency_names.toml";

/// @brief What declared dependencies are matched against.
struct DependencyContext
{
    /// @brief Loaded packages of the configured books and custom packages.
    std::vector<core::PackageNode> packages;
    /// @brief Name rules (kDependencyNamesPath).
    core::DependencyNameRules rules;
    /// @brief Problems met while loading, for the user: a book or the rules that could not
    ///        be read, or a missing base book.
    std::vector<std::string> notes;
};

/// @brief Loads the packages and rules that declared dependencies are matched against.
///
/// @details Loads the configured books and custom packages as the menu does (a tracked
/// package without a locked release is listed). When they cannot be loaded, only the
/// recipes of @p recipes are matched; the reason becomes a note. The recipes of @p recipes
/// that the configuration does not load (another `--file`) are added either way.
///
/// @param config Loaded configuration.
/// @param recipes Recipes of the custom packages file the command works on.
/// @return The packages, the rules, and notes; never throws for a book or rules problem.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] DependencyContext
load_dependency_context(const core::DistroConfig &config,
                        const std::vector<core::CustomRecipe> &recipes);

/// @brief Describes a matched declaration for a recipe comment.
/// @param match The match.
/// @return `glib-2.0 >= 2.70 (pkg-config, meson.build): blfs:glib2`; the package part is
///         `base system`, or `not found` for an unmatched name, and `optional` follows the
///         file for a declaration the build can do without.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string dependency_match_text(const core::DependencyMatch &match);

/// @brief Returns the lock keys of declarations (core::declared_dependency_key()).
/// @param declared Merged declarations.
/// @return The keys, sorted and unique.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::string>
declared_dependency_keys(const std::vector<core::DeclaredDependency> &declared);

/// @brief Returns the crates a `build = "cargo"` release vendors.
/// @param inspection What the release archive told.
/// @param id Package ID, for the message.
/// @param version Version of the release, for the message.
/// @return The crates of its `Cargo.lock`.
/// @throws std::runtime_error If the release has no usable `Cargo.lock`: without it the
///         offline build cannot get its crates.
[[nodiscard]] const std::vector<core::VendoredCrate> &
cargo_release_crates(const runner::SourceInspection &inspection, const std::string &id,
                     const std::string &version);

} // namespace alfs::cli
