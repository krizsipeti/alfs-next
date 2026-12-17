#include "alfs/tui/PlaceholderSettings.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>

namespace alfs::tui
{
namespace
{
/// @brief Appends a value once.
/// @param list List to extend.
/// @param value Value to add when missing.
/// @throws None.
void add_once(std::vector<std::string> &list, const std::string &value)
{
    if (std::ranges::find(list, value) == list.end())
        list.push_back(value);
}

/// @brief Returns the configured value of a key, written under the key or one of its aliases.
/// @param config Configuration with `[replaceables]`.
/// @param rules Aliases of placeholders.
/// @param key Key from core::PlaceholderRules::canonical().
/// @return The value under the key itself, else under an alias, else no value.
/// @throws None.
std::optional<std::string> configured_value(const core::DistroConfig &config,
                                            const core::PlaceholderRules &rules,
                                            std::string_view key)
{
    if (const auto found = config.replaceables.find(std::string(key));
        found != config.replaceables.end())
        return found->second;
    for (const auto &[spelling, value] : config.replaceables)
    {
        if (rules.canonical(spelling) == key)
            return value;
    }
    return std::nullopt;
}
} // namespace

/// @brief Returns the value commands get: the configured value, else the default.
///
/// @return Value, or an empty string when the commands are left out.
/// @throws None.
std::string PlaceholderSetting::effective_value() const
{
    if (configured)
        return *configured;
    return default_value.value_or("");
}

/// @brief Lists the placeholders the wanted packages ask the user for, one per key.
///
/// @param packages Every loaded package.
/// @param wanted Tells whether a package is selected or pulled in by the selection.
/// @param rules Aliases, defaults, and descriptions of placeholders.
/// @param config Configuration with `[replaceables]` and `[system]` values.
/// @return Settings sorted by key.
/// @throws Whatever @p wanted throws.
std::vector<PlaceholderSetting>
list_placeholder_settings(const std::vector<core::PackageNode> &packages,
                          const std::function<bool(const core::PackageNode &)> &wanted,
                          const core::PlaceholderRules &rules, const core::DistroConfig &config)
{
    std::map<std::string, PlaceholderSetting> by_key;
    for (const core::PackageNode &package : packages)
    {
        if (package.user_placeholders.empty() || !wanted(package))
            continue;
        for (const std::string &spelling : package.user_placeholders)
        {
            const std::string key = rules.canonical(spelling);
            auto [entry, inserted] = by_key.try_emplace(key);
            PlaceholderSetting &setting = entry->second;
            if (inserted)
            {
                setting.key = key;
                setting.book = package.book;
                setting.default_value = rules.default_value(key, package.book, config);
                setting.configured = configured_value(config, rules, key);
                setting.description = rules.description(key);
            }
            add_once(setting.spellings, spelling);
            add_once(setting.packages, package.node_id);
        }
    }
    std::vector<PlaceholderSetting> result;
    result.reserve(by_key.size());
    for (auto &entry : by_key)
        result.push_back(std::move(entry.second));
    return result;
}

/// @brief Stores an edited placeholder value in `[replaceables]`.
///
/// @param config Configuration to update.
/// @param rules Aliases and defaults of placeholders.
/// @param key Key from core::PlaceholderRules::canonical().
/// @param book Book whose default applies.
/// @param value Edited value.
/// @throws None.
void store_placeholder_value(core::DistroConfig &config, const core::PlaceholderRules &rules,
                             std::string_view key, core::BookSource book, std::string_view value)
{
    std::erase_if(config.replaceables,
                  [&rules, key](const auto &entry) { return rules.canonical(entry.first) == key; });
    const std::optional<std::string> default_value = rules.default_value(key, book, config);
    // An empty password falls back to the default, so it is not stored either.
    const bool empty_password = value.empty() && core::is_password_placeholder(key);
    if (default_value ? *default_value == value || empty_password : value.empty())
        return;
    config.replaceables.emplace(std::string(key), std::string(value));
}

} // namespace alfs::tui
