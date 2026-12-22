#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace alfs::core
{
/// @brief Reads a string member of a JSON object that a person may have edited.
/// @details Unlike `nlohmann::json::value()`, a member of the wrong type, or
/// an @p object that is not an object, gives @p fallback instead of throwing.
/// Used for build-state.json and other files alfs-next reads back.
/// @param object JSON value.
/// @param key Member name.
/// @param fallback Result when the member is missing or not a string.
/// @return The string, or @p fallback.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string json_string(const nlohmann::json &object, std::string_view key,
                                      std::string_view fallback = {});

/// @brief Reads a boolean member like json_string().
/// @param object JSON value.
/// @param key Member name.
/// @param fallback Result when the member is missing or not a boolean.
/// @return The boolean, or @p fallback.
/// @throws None.
[[nodiscard]] bool json_bool(const nlohmann::json &object, std::string_view key,
                             bool fallback = false) noexcept;

/// @brief Reads an integer member like json_string().
/// @param object JSON value.
/// @param key Member name.
/// @param fallback Result when the member is missing, not an integer, or out of range.
/// @return The integer, or @p fallback.
/// @throws None.
[[nodiscard]] std::int64_t json_int64(const nlohmann::json &object, std::string_view key,
                                      std::int64_t fallback = 0) noexcept;

/// @brief Tells whether text is well-formed UTF-8.
/// @details Follows RFC 3629: overlong forms, UTF-16 surrogates, and code points above U+10FFFF
/// are invalid, as is a sequence cut short.
/// @param text Bytes to check.
/// @return True when @p text is valid UTF-8 (the empty text is).
/// @throws None.
[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept;

/// @brief Stores bytes that need not be UTF-8, such as a file name, in a JSON object exactly.
/// @details JSON strings hold only UTF-8. Valid UTF-8 goes to @p key unchanged. Other bytes go
/// to @p key with each invalid sequence replaced by U+FFFD, for readers that know only that
/// member, and exactly, as lowercase hexadecimal, to `<key>_hex`; json_bytes() reads both.
/// @param object JSON object to extend (a null value becomes an object).
/// @param key Member name.
/// @param bytes Bytes to store.
/// @throws std::bad_alloc If memory runs out.
void set_json_bytes(nlohmann::json &object, std::string_view key, std::string_view bytes);

/// @brief Reads a member written by set_json_bytes().
/// @details `<key>_hex` wins when it is a string of hexadecimal digit pairs; otherwise this is
/// json_string() of @p key.
/// @param object JSON value.
/// @param key Member name.
/// @param fallback Result when neither member is usable.
/// @return The exact bytes, or @p fallback.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string json_bytes(const nlohmann::json &object, std::string_view key,
                                     std::string_view fallback = {});

/// @brief Serializes JSON with indentation, outside the caller's translation unit.
///
/// @details Equivalent to `value.dump(indent)`. GCC 16 reports a false
/// `-Warray-bounds` on the `shared_ptr` output adapter of `dump()` once it is
/// inlined into some callers (`ExecutorExport.cpp`); calling this out-of-line
/// function there keeps the build free of warnings.
/// @param value JSON value.
/// @param indent Spaces per level.
/// @return The serialized text, without a trailing newline.
/// @throws nlohmann::json::type_error For invalid UTF-8 in a string.
[[nodiscard]] std::string json_text(const nlohmann::json &value, int indent);
} // namespace alfs::core
