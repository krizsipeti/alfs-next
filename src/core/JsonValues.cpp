#include "alfs/core/JsonValues.hpp"

#include <cstddef>
#include <limits>
#include <string>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief Finds a member of a JSON object.
/// @param object JSON value.
/// @param key Member name.
/// @return The member, or null when @p object is not an object or lacks it.
/// @throws None.
// The lookup of a string_view key does not throw; nlohmann's find() is just not noexcept.
// NOLINTNEXTLINE(bugprone-exception-escape)
const nlohmann::json *member(const nlohmann::json &object, std::string_view key) noexcept
{
    if (!object.is_object())
        return nullptr;
    const auto found = object.find(key);
    return found == object.end() ? nullptr : &*found;
}

/// @brief Gives the length of the UTF-8 sequence a lead byte starts and its second byte's range.
/// @param lead First byte of the sequence.
/// @param low Set to the smallest allowed second byte.
/// @param high Set to the largest allowed second byte.
/// @return 1 for ASCII, 2 to 4 for a lead byte, 0 for a byte no valid sequence starts with.
/// @throws None.
std::size_t utf8_sequence_length(unsigned char lead, unsigned char &low,
                                 unsigned char &high) noexcept
{
    low = 0x80;
    high = 0xBF;
    if (lead < 0x80)
        return 1;
    if (lead >= 0xC2 && lead <= 0xDF)
        return 2;
    if (lead == 0xE0)
        low = 0xA0; // no overlong three-byte forms
    if (lead == 0xED)
        high = 0x9F; // no UTF-16 surrogates
    if (lead >= 0xE0 && lead <= 0xEF)
        return 3;
    if (lead == 0xF0)
        low = 0x90; // no overlong four-byte forms
    if (lead == 0xF4)
        high = 0x8F; // nothing above U+10FFFF
    if (lead >= 0xF0 && lead <= 0xF4)
        return 4;
    return 0;
}

/// @brief Gives the value of a hexadecimal digit.
/// @param digit Character to read.
/// @return 0 to 15, or -1 for a character that is no hexadecimal digit.
/// @throws None.
int hex_digit_value(char digit) noexcept
{
    if (digit >= '0' && digit <= '9')
        return digit - '0';
    if (digit >= 'a' && digit <= 'f')
        return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F')
        return digit - 'A' + 10;
    return -1;
}

/// @brief Decodes hexadecimal digit pairs.
/// @param hex Text to decode.
/// @param bytes Set to the decoded bytes.
/// @return False, leaving @p bytes unspecified, when @p hex has an odd length or a non-digit.
/// @throws std::bad_alloc If memory runs out.
bool decode_hex(std::string_view hex, std::string &bytes)
{
    if (hex.size() % 2 != 0)
        return false;
    bytes.clear();
    bytes.reserve(hex.size() / 2);
    for (std::size_t index = 0; index < hex.size(); index += 2)
    {
        const int high = hex_digit_value(hex[index]);
        const int low = hex_digit_value(hex[index + 1]);
        if (high < 0 || low < 0)
            return false;
        bytes.push_back(static_cast<char>((high << 4) | low));
    }
    return true;
}
} // namespace

bool is_valid_utf8(std::string_view text) noexcept
{
    std::size_t index = 0;
    while (index < text.size())
    {
        unsigned char low = 0;
        unsigned char high = 0;
        const std::size_t length =
            utf8_sequence_length(static_cast<unsigned char>(text[index]), low, high);
        if (length == 0 || text.size() - index < length)
            return false;
        if (length > 1)
        {
            const auto second = static_cast<unsigned char>(text[index + 1]);
            if (second < low || second > high)
                return false;
            for (std::size_t next = index + 2; next < index + length; ++next)
            {
                const auto byte = static_cast<unsigned char>(text[next]);
                if (byte < 0x80 || byte > 0xBF)
                    return false;
            }
        }
        index += length;
    }
    return true;
}

void set_json_bytes(nlohmann::json &object, std::string_view key, std::string_view bytes)
{
    const std::string name(key);
    if (is_valid_utf8(bytes))
    {
        object[name] = std::string(bytes);
        return;
    }
    // nlohmann's replacing serializer turns each invalid sequence into U+FFFD.
    const std::string quoted = nlohmann::json(std::string(bytes))
                                   .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    object[name] = nlohmann::json::parse(quoted).get<std::string>();
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string hex;
    hex.reserve(bytes.size() * 2);
    for (const char byte : bytes)
    {
        const auto value = static_cast<unsigned char>(byte);
        hex.push_back(kDigits[value >> 4U]);
        hex.push_back(kDigits[value & 0x0FU]);
    }
    object[name + "_hex"] = std::move(hex);
}

std::string json_bytes(const nlohmann::json &object, std::string_view key,
                       std::string_view fallback)
{
    const nlohmann::json *hex = member(object, std::string(key) + "_hex");
    std::string bytes;
    if (hex != nullptr && hex->is_string() &&
        decode_hex(hex->get_ref<const std::string &>(), bytes))
        return bytes;
    return json_string(object, key, fallback);
}

std::string json_string(const nlohmann::json &object, std::string_view key,
                        std::string_view fallback)
{
    const nlohmann::json *value = member(object, key);
    return value != nullptr && value->is_string() ? value->get<std::string>()
                                                  : std::string(fallback);
}

// get<>() is called only after the type check, so it does not throw.
// NOLINTNEXTLINE(bugprone-exception-escape)
bool json_bool(const nlohmann::json &object, std::string_view key, bool fallback) noexcept
{
    const nlohmann::json *value = member(object, key);
    return value != nullptr && value->is_boolean() ? value->get<bool>() : fallback;
}

// get<>() is called only after the type checks, so it does not throw.
// NOLINTNEXTLINE(bugprone-exception-escape)
std::int64_t json_int64(const nlohmann::json &object, std::string_view key,
                        std::int64_t fallback) noexcept
{
    const nlohmann::json *value = member(object, key);
    if (value == nullptr)
        return fallback;
    if (value->is_number_integer() && !value->is_number_unsigned())
        return value->get<std::int64_t>();
    if (value->is_number_unsigned())
    {
        const auto unsigned_value = value->get<std::uint64_t>();
        return unsigned_value <=
                       static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                   ? static_cast<std::int64_t>(unsigned_value)
                   : fallback;
    }
    return fallback;
}

std::string json_text(const nlohmann::json &value, int indent)
{
    return value.dump(indent);
}
} // namespace alfs::core
