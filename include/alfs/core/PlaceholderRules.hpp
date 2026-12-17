#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/Config.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
/// @brief Spellings and default values of book placeholders (`rules/placeholders.toml`).
///
/// @details Books ask the reader for values such as `<username>` or `<wlan0>`.
/// `[aliases]` maps other spellings of the same value (`<LOGIN>`,
/// `<loginname>`) onto one key, the key of `[replaceables]` in `distro.toml`.
/// `[defaults]` (every book) and `[defaults.<book>]` (one book) give a key
/// a value built from `[system]` settings: `{hostname}`, `{domain}`,
/// `{DOMAIN}` (upper case), `{fqdn}` (`hostname.domain`), and `{xkb_layout}`
/// (derived from the console keymap). A default whose setting is empty has
/// no value, so it never stands in for a user or host name of its own.
/// `[descriptions]` explains a key in the configurator.
class PlaceholderRules
{
public:
    /// @brief Loads the rules, returning empty rules when the file is absent.
    ///
    /// @param toml_path TOML file to read.
    /// @return Parsed rules.
    /// @throws std::runtime_error If the TOML is invalid, a placeholder is not written
    ///         as `<name>`, an alias points to another alias, a book table is unknown,
    ///         or a default uses an unknown `{variable}`.
    static PlaceholderRules load_from_file(const std::filesystem::path &toml_path);

    /// @brief Returns the key a placeholder spelling is stored under.
    ///
    /// @param placeholder Placeholder written as `<name>`.
    /// @return The aliased key, or @p placeholder itself.
    /// @throws None.
    [[nodiscard]] std::string canonical(std::string_view placeholder) const;

    /// @brief Returns the other spellings of a key.
    ///
    /// @param key Key from canonical().
    /// @return Aliases mapped onto @p key, in sorted order.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> aliases_of(std::string_view key) const;

    /// @brief Returns the explanation of a key for the configurator.
    ///
    /// @param key Key from canonical().
    /// @return Description, or an empty string.
    /// @throws None.
    [[nodiscard]] std::string description(std::string_view key) const;

    /// @brief Returns the default value of a key for one book.
    ///
    /// @param key Key from canonical().
    /// @param book Book whose commands use the placeholder.
    /// @param config Configuration whose `[system]` values fill the default.
    /// @return Default value, or no value when there is none or a setting it needs is empty.
    /// @throws None.
    [[nodiscard]] std::optional<std::string> default_value(std::string_view key, BookSource book,
                                                           const DistroConfig &config) const;

    /// @brief Returns the value of every known placeholder spelling for one book.
    ///
    /// @details `[replaceables]` values (written under a key or an alias) win
    /// over defaults; an empty configured value removes a default. Every
    /// alias of a key with a value is listed with that value.
    ///
    /// @param book Book being loaded.
    /// @param config Configuration with `[replaceables]` and `[system]` values.
    /// @return Non-empty values keyed by the spelling written as `<name>`.
    /// @throws None.
    [[nodiscard]] std::map<std::string, std::string> values_for(BookSource book,
                                                                const DistroConfig &config) const;

private:
    /// @brief Alias spelling mapped to its key.
    std::map<std::string, std::string, std::less<>> aliases_;
    /// @brief Default templates of every book.
    std::map<std::string, std::string, std::less<>> defaults_;
    /// @brief Default templates of one book (lowercase book name), overriding defaults_.
    std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>>
        book_defaults_;
    /// @brief Key explanations.
    std::map<std::string, std::string, std::less<>> descriptions_;
};

/// @brief Derives an XKB layout from a console keymap such as `de-latin1`.
///
/// @param keymap Console keymap of `[system]`.
/// @return The two-letter layout before `-` (with the `uk` -> `gb` and `sv` -> `se`
///         spellings of XKB), or an empty string when the keymap has no such prefix.
/// @throws None.
[[nodiscard]] std::string xkb_layout_from_keymap(std::string_view keymap);

/// @brief Returns a warning when `<username>` resolves to a name absent from `[[users]]`.
///
/// @details Empty values and `"root"` are ignored; any other resolved name
/// is checked against `config.accounts.users` so `plan` can warn before a
/// package step runs `usermod` on a missing user.
///
/// @param config Configuration with `[replaceables]` and `[[users]]`.
/// @param rules Loaded placeholder rules (handles `<username>` aliases too).
/// @return Warning text when `<username>` is missing from `[[users]]`, or `std::nullopt`.
/// @throws None.
[[nodiscard]] std::optional<std::string>
missing_username_account_warning(const DistroConfig &config, const PlaceholderRules &rules);

/// @brief Value of a password book placeholder that `[replaceables]` does not set.
inline constexpr std::string_view kDefaultPlaceholderPassword = "alfs-default";

/// @brief Tells whether a book placeholder asks for a password.
/// @details True when the name contains `password`, `secret`, or `passphrase`
/// in any case (`<password>`, `<new-password>`, `<site-password>`). Such a
/// placeholder defaults to #kDefaultPlaceholderPassword, is still listed among
/// the values a package asks for, and can be set in `[replaceables]`.
/// @param placeholder Name with or without the angle brackets.
/// @return True for a password placeholder.
/// @throws None.
[[nodiscard]] bool is_password_placeholder(std::string_view placeholder);

} // namespace alfs::core
