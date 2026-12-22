#include "alfs/tui/ValueSetting.hpp"

#include "alfs/core/Config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::tui
{
/// @brief Tells whether a setting opens a choice list.
///
/// @param setting Setting.
/// @return True when it has preset values or a `choices_source`.
/// @throws None.
bool has_value_choices(const ValueSetting &setting)
{
    return !setting.choices.empty() || static_cast<bool>(setting.choices_source);
}

/// @brief Returns a setting's preset values.
///
/// @param setting Setting.
/// @return `choices_source()` when set, else `choices`.
/// @throws Whatever `setting.choices_source` throws.
std::vector<ValueChoice> preset_value_choices(const ValueSetting &setting)
{
    return setting.choices_source ? setting.choices_source() : setting.choices;
}

/// @brief Returns the entries of a setting's choice list, without "Custom value...".
///
/// @param setting Setting.
/// @return Choices in display order, the empty value first for optional settings.
/// @throws None.
std::vector<ValueChoice> value_choices(const ValueSetting &setting)
{
    std::vector<ValueChoice> choices = preset_value_choices(setting);
    const bool optional = !setting.empty_text.empty();
    if (optional && std::ranges::none_of(choices, [](const ValueChoice &choice)
                                         { return choice.value.empty(); }))
    {
        choices.insert(choices.begin(), {"", setting.empty_description});
    }
    return choices;
}

/// @brief Formats the choice list rows with the values padded to one column.
///
/// @param setting Setting; adds the "Custom value..." row when it allows custom values.
/// @param choices Entries from value_choices().
/// @return One row per choice, then the custom row when allowed.
/// @throws None.
std::vector<std::string> format_value_choices(const ValueSetting &setting,
                                              const std::vector<ValueChoice> &choices)
{
    std::vector<std::string> shown;
    shown.reserve(choices.size());
    std::size_t width = kCustomChoiceLabel.size();
    for (const ValueChoice &choice : choices)
    {
        shown.push_back(choice.value.empty() ? "(" + setting.empty_text + ")" : choice.value);
        width = std::max(width, shown.back().size());
    }
    // Three spaces after the widest value keep the descriptions in one column.
    const auto row = [width](std::string value, const std::string &description)
    {
        value.resize(width + 3, ' ');
        return value + description;
    };
    std::vector<std::string> rows;
    rows.reserve(choices.size() + 1);
    for (std::size_t index = 0; index < choices.size(); ++index)
    {
        rows.push_back(row(shown[index], choices[index].description));
    }
    if (setting.allow_custom)
    {
        rows.push_back(row(std::string(kCustomChoiceLabel), "Type any value"));
    }
    return rows;
}

/// @brief Returns the row to highlight when the choice list opens.
///
/// @param setting Setting with the current value.
/// @param choices Entries from value_choices().
/// @return Index of the current value, the custom row for another value, or 0.
/// @throws None.
int initial_choice_index(const ValueSetting &setting, const std::vector<ValueChoice> &choices)
{
    const std::string current = setting.value == nullptr ? std::string() : *setting.value;
    const auto match = std::ranges::find_if(choices, [&](const ValueChoice &choice)
                                            { return choice.value == current; });
    if (match != choices.end())
    {
        return static_cast<int>(match - choices.begin());
    }
    return setting.allow_custom ? static_cast<int>(choices.size()) : 0;
}

/// @brief Removes leading and trailing spaces and tabs.
/// @param text Typed text.
/// @return Trimmed text.
/// @throws None.
std::string trim_blanks(std::string_view text)
{
    const std::size_t first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos)
    {
        return {};
    }
    const std::size_t last = text.find_last_not_of(" \t");
    return std::string(text.substr(first, last - first + 1));
}

/// @brief Checks a trimmed value before it is stored.
/// @param setting Setting; a required setting rejects the empty value.
/// @param value Trimmed value.
/// @return Error message, or an empty string when the value may be stored.
/// @throws Whatever `setting.validate` throws.
std::string check_value(const ValueSetting &setting, std::string_view value)
{
    if (value.empty())
    {
        return setting.empty_text.empty() ? "A value is required." : std::string();
    }
    if (!setting.allow_custom &&
        std::ranges::none_of(preset_value_choices(setting),
                             [&](const ValueChoice &choice) { return choice.value == value; }))
    {
        return "Choose one of the listed values.";
    }
    return setting.validate ? setting.validate(value) : std::string();
}

/// @brief Validator accepting whole numbers in a range.
/// @param low Smallest value.
/// @param high Largest value.
/// @param what Name used in the error.
/// @return Validator returning an error for other text.
/// @throws None.
ValueValidator number_validator(long long low, long long high, std::string what)
{
    return [low, high, what = std::move(what)](std::string_view text) -> std::string
    {
        long long number = 0;
        const std::string digits(text);
        const char *end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, number);
        if (parsed.ec != std::errc{} || parsed.ptr != end || number < low || number > high)
        {
            return what + " must be a whole number from " + std::to_string(low) + " to " +
                   std::to_string(high) + ".";
        }
        return {};
    };
}

/// @brief Validator for a `[books].*_revision` pin.
/// @return Validator accepting an empty value, commit hashes, tags, and branch names.
/// @throws None.
ValueValidator book_revision_validator()
{
    return [](std::string_view value)
    {
        return core::is_valid_book_revision(value)
                   ? std::string()
                   : std::string("A revision is a commit hash, tag, or branch name of letters, "
                                 "digits, and ._/+- characters, not starting with - or /.");
    };
}

/// @brief Validator accepting only letters, digits, and the given punctuation.
/// @param allowed Punctuation characters allowed besides letters and digits.
/// @param what Name used in the error.
/// @return Validator returning an error for other characters.
/// @throws None.
ValueValidator characters_validator(std::string allowed, std::string what)
{
    return [allowed = std::move(allowed), what = std::move(what)](std::string_view value)
    {
        const bool valid =
            std::ranges::all_of(value,
                                [&](unsigned char ch)
                                {
                                    return std::isalnum(ch) != 0 ||
                                           allowed.find(static_cast<char>(ch)) != std::string::npos;
                                });
        if (valid)
        {
            return std::string();
        }
        return allowed.empty()
                   ? what + " may contain only letters and digits."
                   : what + " may contain only letters, digits, and " + allowed + " characters.";
    };
}

/// @brief Marks the host's value among presets, or adds it first when missing.
/// @param choices Presets.
/// @param host_value Host value; empty, `C`, and `POSIX` are ignored.
/// @return Presets with the host's value.
/// @throws None.
std::vector<ValueChoice> with_host_value(std::vector<ValueChoice> choices,
                                         std::string_view host_value)
{
    if (host_value.empty() || host_value == "C" || host_value == "POSIX")
    {
        return choices;
    }
    const auto existing = std::ranges::find_if(choices, [&](const ValueChoice &choice)
                                               { return choice.value == host_value; });
    if (existing != choices.end())
    {
        existing->description += " (this host)";
    }
    else
    {
        choices.insert(choices.begin(), {std::string(host_value), "This host's setting"});
    }
    return choices;
}

/// @brief Returns the host's time zone (from the /etc/localtime link), or an empty string.
/// @return Zone name such as `Europe/Budapest`.
/// @throws None.
std::string host_timezone()
{
    std::error_code error;
    const std::string target = std::filesystem::read_symlink("/etc/localtime", error).string();
    constexpr std::string_view kZoneinfoMarker = "zoneinfo/";
    const std::size_t marker = target.find(kZoneinfoMarker);
    if (error || marker == std::string::npos)
    {
        return {};
    }
    return target.substr(marker + kZoneinfoMarker.size());
}

/// @brief Returns the host's locale (from LANG), or an empty string.
/// @return Locale such as `hu_HU.UTF-8`.
/// @throws None.
std::string host_locale()
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once while building the menu.
    const char *lang = std::getenv("LANG");
    return lang == nullptr ? std::string() : std::string(lang);
}
} // namespace alfs::tui
