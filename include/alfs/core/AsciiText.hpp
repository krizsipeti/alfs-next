#pragma once

#include <string>
#include <string_view>

namespace alfs::core
{

/// @brief Tells whether a character is an ASCII letter or digit.
///
/// @details The check is independent of the C locale, unlike `std::isalnum()`.
///
/// @param ch Character.
/// @return True for `0`-`9`, `a`-`z`, and `A`-`Z`.
/// @throws None.
[[nodiscard]] bool is_ascii_alnum(char ch);

/// @brief Tells whether a character is an ASCII letter.
///
/// @details The check is independent of the C locale, unlike `std::isalpha()`.
///
/// @param ch Character.
/// @return True for `a`-`z` and `A`-`Z`.
/// @throws None.
[[nodiscard]] bool is_ascii_alpha(char ch);

/// @brief Tells whether a character is an ASCII decimal digit.
///
/// @details The check is independent of the C locale, unlike `std::isdigit()`.
///
/// @param ch Character.
/// @return True for `0`-`9`.
/// @throws None.
[[nodiscard]] bool is_ascii_digit(char ch);

/// @brief Tells whether a character is an ASCII hexadecimal digit.
///
/// @details The check is independent of the C locale, unlike `std::isxdigit()`.
///
/// @param ch Character.
/// @return True for `0`-`9`, `a`-`f`, and `A`-`F`.
/// @throws None.
[[nodiscard]] bool is_ascii_hex_digit(char ch);

/// @brief Lowers an ASCII letter.
///
/// @details Characters outside `A`-`Z` are returned unchanged, so the result is
/// independent of the C locale, unlike `std::tolower()`.
///
/// @param ch Character.
/// @return The letter in lower case, or @p ch unchanged.
/// @throws None.
[[nodiscard]] char ascii_lower_char(char ch);

/// @brief Lowers the ASCII letters of a text.
///
/// @details Characters outside `A`-`Z` are returned unchanged, so the result is
/// independent of the C locale, unlike `std::tolower()`.
///
/// @param text Text.
/// @return The text with `A`-`Z` lowered.
/// @throws std::bad_alloc If the result cannot be stored.
[[nodiscard]] std::string ascii_lower(std::string_view text);

} // namespace alfs::core
