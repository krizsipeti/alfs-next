#pragma once

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/runner/SourceFetch.hpp"

#include <cstddef>
#include <filesystem>
#include <string>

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

} // namespace alfs::cli
