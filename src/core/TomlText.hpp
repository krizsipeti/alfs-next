#pragma once

#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief Internal helpers of core for writing TOML text by hand (the custom package lock
///        and recipes), where comments and the layout matter.

namespace alfs::core::detail
{

/// @brief Quotes a text as a TOML basic string.
/// @param text Text to quote.
/// @return The quoted text with `"`, `\`, and control characters escaped.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string toml_quote(std::string_view text);

/// @brief Writes strings as a one-line TOML array.
/// @param values Strings to write.
/// @return `["a", "b"]`, each string quoted with toml_quote().
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string toml_string_array(const std::vector<std::string> &values);

} // namespace alfs::core::detail
