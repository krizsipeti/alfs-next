#include "alfs/core/PlaceholderRules.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief Book names allowed as `[defaults.<book>]` tables.
constexpr std::array<std::string_view, 6> kBookNames = {"lfs",  "mlfs", "blfs",
                                                        "glfs", "slfs", "custom"};

/// @brief Variables a default template may use.
constexpr std::array<std::string_view, 6> kVariables = {"hostname", "domain",     "DOMAIN",
                                                        "fqdn",     "xkb_layout", "username"};

/// @brief Tells whether a text is written as a placeholder `<name>`.
/// @param text Key or value from the rules.
/// @return True for `<` + at least one character + `>`.
/// @throws None.
bool is_placeholder(std::string_view text)
{
    return text.size() >= 3 && text.front() == '<' && text.back() == '>';
}

/// @brief Rejects a rules entry that is not written as `<name>`.
/// @param text Key or value from the rules.
/// @param table Table name used in the error.
/// @throws std::runtime_error If @p text is not a placeholder.
void require_placeholder(std::string_view text, std::string_view table)
{
    if (!is_placeholder(text))
        throw std::runtime_error("Invalid placeholder '" + std::string(text) + "' in [" +
                                 std::string(table) + "] of the placeholder rules");
}

/// @brief Returns the lowercase name of a book, as used by `[defaults.<book>]`.
/// @param book Book source.
/// @return Name such as `blfs`.
/// @throws None.
std::string_view book_name(BookSource book)
{
    switch (book)
    {
    case BookSource::LFS:
        return "lfs";
    case BookSource::MLFS:
        return "mlfs";
    case BookSource::BLFS:
        return "blfs";
    case BookSource::GLFS:
        return "glfs";
    case BookSource::SLFS:
        return "slfs";
    case BookSource::Custom:
        return "custom";
    }
    return "";
}

/// @brief Returns the value of a template variable.
/// @param name Variable name without braces.
/// @param config Configuration with `[system]` values and `[[users]]`.
/// @return Value, empty when the settings it needs are empty.
/// @throws None.
std::string variable_value(std::string_view name, const DistroConfig &config)
{
    if (name == "hostname")
        return config.hostname;
    if (name == "domain")
        return config.domain_name;
    if (name == "DOMAIN")
    {
        std::string upper = config.domain_name;
        std::ranges::transform(upper, upper.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::toupper(ch)); });
        return upper;
    }
    if (name == "fqdn")
        return config.hostname.empty() || config.domain_name.empty()
                   ? std::string()
                   : config.hostname + "." + config.domain_name;
    if (name == "xkb_layout")
        return xkb_layout_from_keymap(config.keymap);
    if (name == "username")
        return config.accounts.users.empty() ? std::string() : config.accounts.users.front().name;
    return "";
}

/// @brief Fills the `{variable}` references of a default template.
/// @param text Template such as `{hostname}.{domain}`.
/// @param config Configuration with `[system]` values; null only checks the names.
/// @return Filled text, or no value when a variable is empty.
/// @throws std::runtime_error If the template uses an unknown or unclosed variable.
std::optional<std::string> expand_template(std::string_view text, const DistroConfig *config)
{
    std::string result;
    std::size_t position = 0;
    while (position < text.size())
    {
        const std::size_t open = text.find('{', position);
        result.append(text.substr(position, open - position));
        if (open == std::string_view::npos)
            break;
        const std::size_t close = text.find('}', open);
        if (close == std::string_view::npos)
            throw std::runtime_error("Unclosed variable in placeholder default '" +
                                     std::string(text) + "'");
        const std::string_view name = text.substr(open + 1, close - open - 1);
        if (std::ranges::find(kVariables, name) == kVariables.end())
            throw std::runtime_error("Unknown variable {" + std::string(name) +
                                     "} in placeholder default '" + std::string(text) + "'");
        if (config != nullptr)
        {
            const std::string value = variable_value(name, *config);
            if (value.empty())
                return std::nullopt;
            result += value;
        }
        position = close + 1;
    }
    return result;
}

/// @brief Reads one table of placeholder default templates.
/// @param table `[defaults]` or `[defaults.<book>]` table; sub-tables are skipped.
/// @param name Table name used in errors.
/// @return Templates keyed by placeholder.
/// @throws std::runtime_error If a key is not a placeholder, a value is not a string,
///         or a template is invalid.
std::map<std::string, std::string, std::less<>> read_defaults(const toml::table &table,
                                                              std::string_view name)
{
    std::map<std::string, std::string, std::less<>> result;
    for (const auto &[key, node] : table)
    {
        if (node.is_table())
            continue;
        require_placeholder(key.str(), name);
        const auto value = node.value<std::string>();
        if (!value)
            throw std::runtime_error("Placeholder default '" + std::string(key.str()) +
                                     "' must be a string");
        (void)expand_template(*value, nullptr);
        result.emplace(std::string(key.str()), *value);
    }
    return result;
}
} // namespace

/// @brief Loads aliases, defaults, and descriptions from TOML.
///
/// @param toml_path TOML file to read.
/// @return Parsed rules; empty when the file is absent.
/// @throws std::runtime_error If the TOML or one of its entries is invalid.
PlaceholderRules PlaceholderRules::load_from_file(const std::filesystem::path &toml_path)
{
    PlaceholderRules rules;
    if (!std::filesystem::exists(toml_path))
        return rules;
    const toml::table document = toml::parse_file(toml_path.string());
    if (const auto *aliases = document["aliases"].as_table())
    {
        for (const auto &[alias, node] : *aliases)
        {
            const auto key = node.value<std::string>();
            require_placeholder(alias.str(), "aliases");
            if (!key)
                throw std::runtime_error("Alias '" + std::string(alias.str()) +
                                         "' must name a placeholder string");
            require_placeholder(*key, "aliases");
            rules.aliases_.emplace(std::string(alias.str()), *key);
        }
        for (const auto &[alias, key] : rules.aliases_)
        {
            if (!rules.aliases_.contains(key))
                continue;
            std::string message = "Alias '" + alias;
            message.append("' points to the alias '").append(key);
            message += "'; point it to the key itself";
            throw std::runtime_error(message);
        }
    }
    if (const auto *defaults = document["defaults"].as_table())
    {
        rules.defaults_ = read_defaults(*defaults, "defaults");
        for (const auto &[book, node] : *defaults)
        {
            const auto *table = node.as_table();
            if (table == nullptr)
                continue;
            if (std::ranges::find(kBookNames, book.str()) == kBookNames.end())
                throw std::runtime_error("Unknown book [defaults." + std::string(book.str()) +
                                         "] in the placeholder rules");
            rules.book_defaults_.emplace(
                std::string(book.str()),
                read_defaults(*table, "defaults." + std::string(book.str())));
        }
    }
    if (const auto *descriptions = document["descriptions"].as_table())
    {
        for (const auto &[key, node] : *descriptions)
        {
            require_placeholder(key.str(), "descriptions");
            rules.descriptions_.emplace(std::string(key.str()), node.value_or(std::string()));
        }
    }
    return rules;
}

/// @brief Returns the key a placeholder spelling is stored under.
///
/// @param placeholder Placeholder written as `<name>`.
/// @return The aliased key, or @p placeholder itself.
/// @throws None.
std::string PlaceholderRules::canonical(std::string_view placeholder) const
{
    const auto found = aliases_.find(placeholder);
    return found == aliases_.end() ? std::string(placeholder) : found->second;
}

/// @brief Returns the other spellings of a key.
///
/// @param key Key from canonical().
/// @return Aliases mapped onto @p key, in sorted order.
/// @throws None.
std::vector<std::string> PlaceholderRules::aliases_of(std::string_view key) const
{
    std::vector<std::string> result;
    for (const auto &[alias, target] : aliases_)
    {
        if (target == key)
            result.push_back(alias);
    }
    return result;
}

/// @brief Returns the explanation of a key for the configurator.
///
/// @param key Key from canonical().
/// @return Description, or an empty string.
/// @throws None.
std::string PlaceholderRules::description(std::string_view key) const
{
    const auto found = descriptions_.find(key);
    if (found != descriptions_.end())
        return found->second;
    if (is_password_placeholder(key))
        return "Password the package's commands set or use; " +
               std::string(kDefaultPlaceholderPassword) + " unless set here";
    return std::string();
}

/// @brief Returns the default value of a key for one book.
///
/// @param key Key from canonical().
/// @param book Book whose commands use the placeholder.
/// @param config Configuration whose `[system]` values fill the default.
/// @return Default value, or no value when there is none or a setting it needs is empty.
/// @throws None.
std::optional<std::string> PlaceholderRules::default_value(std::string_view key, BookSource book,
                                                           const DistroConfig &config) const
{
    const std::string *text = nullptr;
    if (const auto table = book_defaults_.find(book_name(book)); table != book_defaults_.end())
    {
        if (const auto found = table->second.find(key); found != table->second.end())
            text = &found->second;
    }
    if (text == nullptr)
    {
        if (const auto found = defaults_.find(key); found != defaults_.end())
            text = &found->second;
    }
    if (text == nullptr)
    {
        if (is_password_placeholder(key))
            return std::string(kDefaultPlaceholderPassword);
        return std::nullopt;
    }
    // Templates were checked while loading, so expanding them cannot throw.
    std::optional<std::string> value = expand_template(*text, &config);
    if (value && value->empty())
        return std::nullopt;
    return value;
}

/// @brief Returns the value of every known placeholder spelling for one book.
///
/// @param book Book being loaded.
/// @param config Configuration with `[replaceables]` and `[system]` values.
/// @return Non-empty values keyed by the spelling written as `<name>`.
/// @throws None.
std::map<std::string, std::string> PlaceholderRules::values_for(BookSource book,
                                                                const DistroConfig &config) const
{
    std::map<std::string, std::string> by_key;
    const auto add_default = [&](const std::string &key)
    {
        if (auto value = default_value(key, book, config))
            by_key.emplace(key, std::move(*value));
    };
    for (const auto &entry : defaults_)
        add_default(entry.first);
    if (const auto table = book_defaults_.find(book_name(book)); table != book_defaults_.end())
    {
        for (const auto &entry : table->second)
            add_default(entry.first);
    }
    // A value written under an alias first, so one written under the key itself wins.
    for (const bool written_as_key : {false, true})
    {
        for (const auto &[spelling, value] : config.replaceables)
        {
            const std::string key = canonical(spelling);
            if ((key == spelling) == written_as_key)
                by_key.insert_or_assign(key, value);
        }
    }
    std::map<std::string, std::string> result;
    for (const auto &[key, value] : by_key)
    {
        if (!value.empty())
            result.emplace(key, value);
    }
    for (const auto &[alias, key] : aliases_)
    {
        if (const auto found = result.find(key); found != result.end())
            result.emplace(alias, found->second);
    }
    return result;
}

/// @brief Derives an XKB layout from a console keymap such as `de-latin1`.
///
/// @param keymap Console keymap of `[system]`.
/// @return The two-letter layout before `-`, or an empty string.
/// @throws None.
std::string xkb_layout_from_keymap(std::string_view keymap)
{
    const std::string_view prefix = keymap.substr(0, keymap.find('-'));
    if (prefix.size() != 2 ||
        !std::ranges::all_of(prefix, [](unsigned char ch) { return ch >= 'a' && ch <= 'z'; }))
        return "";
    if (prefix == "uk")
        return "gb";
    if (prefix == "sv")
        return "se";
    return std::string(prefix);
}

/// @brief Returns a warning when `<username>` resolves to a name absent from `[[users]]`.
/// @param config Configuration with `[replaceables]` and `[[users]]`.
/// @param rules Loaded placeholder rules.
/// @return Warning text when `<username>` is missing from `[[users]]`, or `std::nullopt`.
/// @throws None.
std::optional<std::string> missing_username_account_warning(const DistroConfig &config,
                                                            const PlaceholderRules &rules)
{
    const std::map<std::string, std::string> values = rules.values_for(BookSource::BLFS, config);
    const auto found = values.find("<username>");
    if (found == values.end() || found->second.empty() || found->second == "root")
        return std::nullopt;
    const bool has_user = std::ranges::any_of(config.accounts.users, [&](const UserAccount &user)
                                              { return user.name == found->second; });
    if (has_user)
        return std::nullopt;
    return "<username> resolves to '" + found->second +
           "', which is not listed in [[users]]; packages that run usermod on it will fail "
           "unless you add [[users]] name = '" +
           found->second + "'";
}

bool is_password_placeholder(std::string_view placeholder)
{
    if (placeholder.size() >= 2 && placeholder.front() == '<' && placeholder.back() == '>')
        placeholder = placeholder.substr(1, placeholder.size() - 2);
    std::string lower;
    lower.reserve(placeholder.size());
    for (const unsigned char ch : placeholder)
        lower.push_back(static_cast<char>(std::tolower(ch)));
    return lower.find("password") != std::string::npos ||
           lower.find("secret") != std::string::npos ||
           lower.find("passphrase") != std::string::npos;
}

} // namespace alfs::core
