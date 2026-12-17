#pragma once

#include <filesystem>

namespace alfs::core
{
/// @brief Normalizes a path lexically and drops a trailing separator.
/// @details `std::filesystem::path::lexically_normal()` keeps a trailing `/`
/// as an empty last component, so `/mnt/lfs/` would not compare equal to, or
/// be a prefix of, `/mnt/lfs/usr`. The root `/` stays `/`.
/// @param path Path to normalize.
/// @return Normal form without a trailing separator.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::filesystem::path normal_path(const std::filesystem::path &path);

/// @brief Makes a path absolute and returns its normal_path() form.
/// @param path Path to resolve against the working directory.
/// @return Absolute normal form without a trailing separator.
/// @throws std::filesystem::filesystem_error If the working directory cannot be read.
[[nodiscard]] std::filesystem::path absolute_normal_path(const std::filesystem::path &path);

/// @brief Tells whether a path equals a prefix or lies below it, component-wise.
/// @param path Candidate path.
/// @param prefix Directory; empty never matches.
/// @return True when every component of @p prefix starts @p path.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] bool is_same_or_below(const std::filesystem::path &path,
                                    const std::filesystem::path &prefix);
} // namespace alfs::core
