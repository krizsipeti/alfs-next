#pragma once

/// @file
/// @brief Internal declarations shared by the OverlayTracking*.cpp files; not installed.

#include <filesystem>
#include <string_view>

namespace alfs::runner::detail
{
/// @brief Tells whether @p path equals @p prefix or lies below it (in-root paths).
/// @param path Absolute in-root path.
/// @param prefix Absolute in-root directory.
/// @return True for the directory itself or a descendant.
/// @throws None.
bool same_or_below(std::string_view path, std::string_view prefix);

/// @brief Grants the owner rwx on a directory (we own or are root).
/// @param path Directory.
/// @throws None.
void make_directory_accessible(const std::filesystem::path &path);
} // namespace alfs::runner::detail
