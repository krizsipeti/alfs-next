#pragma once

/// @file
/// @brief Internal declarations shared by the Config*.cpp files; not installed.

#include "alfs/core/Config.hpp"

#include <initializer_list>
#include <string>
#include <string_view>

namespace alfs::core
{
/// @brief Helpers shared between the Config implementation files.
namespace detail
{
/// @brief Throws when a string setting is not one of the allowed values.
/// @param value Loaded value.
/// @param allowed Accepted values.
/// @param message Error text naming the key and the expected values.
/// @throws std::runtime_error If `value` is not in `allowed`.
void require_one_of(const std::string &value, std::initializer_list<std::string_view> allowed,
                    const std::string &message);

} // namespace detail
} // namespace alfs::core
