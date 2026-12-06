#pragma once

#include <string>
#include <string_view>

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

} // namespace alfs::parser::BookArtifactHelpers
