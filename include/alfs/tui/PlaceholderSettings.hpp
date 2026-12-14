#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief One book placeholder listed on the configurator's Book Placeholders page.
struct PlaceholderSetting
{
    /// @brief Key of `[replaceables]` (core::PlaceholderRules::canonical()).
    std::string key;
    /// @brief Spellings the listed packages use, such as `<LOGIN>`, in first-use order.
    std::vector<std::string> spellings;
    /// @brief Node IDs of the listed packages that use the placeholder.
    std::vector<std::string> packages;
    /// @brief Book of the first package; its rules default is offered.
    core::BookSource book = core::BookSource::BLFS;
    /// @brief Rules default for @ref book, when it has one.
    std::optional<std::string> default_value;
    /// @brief Value of `[replaceables]` (under the key or an alias), when configured.
    std::optional<std::string> configured;
    /// @brief Explanation from the rules.
    std::string description;

    /// @brief Returns the value commands get: the configured value, else the default.
    ///
    /// @return Value, or an empty string when the commands are left out.
    /// @throws None.
    [[nodiscard]] std::string effective_value() const;
};

/// @brief Lists the placeholders the wanted packages ask the user for, one per key.
///
/// @param packages Every loaded package (with `user_placeholders`).
/// @param wanted Tells whether a package is selected or pulled in by the selection.
/// @param rules Aliases, defaults, and descriptions of placeholders.
/// @param config Configuration with `[replaceables]` and the `[system]` values of defaults.
/// @return Settings sorted by key.
/// @throws Whatever @p wanted throws.
[[nodiscard]] std::vector<PlaceholderSetting>
list_placeholder_settings(const std::vector<core::PackageNode> &packages,
                          const std::function<bool(const core::PackageNode &)> &wanted,
                          const core::PlaceholderRules &rules, const core::DistroConfig &config);

/// @brief Stores an edited placeholder value in `[replaceables]`.
///
/// @details Entries written under an alias of the key are replaced by one
/// entry under the key. A value equal to the default is not stored, so the
/// placeholder keeps following its `[system]` setting; an empty value is
/// stored only when it overrides a default (it keeps the commands out).
///
/// @param config Configuration to update; its `[system]` values give the default.
/// @param rules Aliases and defaults of placeholders.
/// @param key Key from core::PlaceholderRules::canonical().
/// @param book Book whose default applies.
/// @param value Edited value.
/// @throws None.
void store_placeholder_value(core::DistroConfig &config, const core::PlaceholderRules &rules,
                             std::string_view key, core::BookSource book, std::string_view value);

} // namespace alfs::tui
