#pragma once

#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser::BookArtifactHelpers
{
/// @brief Normalizes a source/package label for artifact matching.
/// @param text Label to normalize.
/// @return Lowercase alphanumeric-only label.
[[nodiscard]] std::string normalize_name(std::string_view text);

/// @brief Trims ASCII whitespace from both ends of text.
/// @param text Text to trim.
/// @return Trimmed copy.
[[nodiscard]] std::string trim_text(std::string text);

/// @brief Splits a grouped package loop plan into package-sized resume units.
/// @param node Grouped package node to inspect.
/// @param package_filenames Package archive filenames to split.
/// @return True when grouped loop splitting is applicable.
[[nodiscard]] bool has_grouped_package_loop(
    const core::PackageNode &node,
    const std::vector<std::string> &package_filenames);

} // namespace alfs::parser::BookArtifactHelpers
