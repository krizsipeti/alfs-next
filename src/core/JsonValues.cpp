#include "alfs/core/JsonValues.hpp"

#include <limits>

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
} // namespace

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
