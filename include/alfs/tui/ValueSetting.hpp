#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief One preset value offered for a value setting.
struct ValueChoice
{
    /// @brief Stored value; empty for the "not set" entry.
    std::string value;
    /// @brief Short explanation shown next to the value.
    std::string description;
};

/// @brief Checks a typed value; returns an error message, or an empty string when valid.
using ValueValidator = std::function<std::string(std::string_view)>;

/// @brief A configurator setting edited through a dialog instead of an inline text field.
///
/// @details Enter on its row opens a list of `choices` (plus the empty value
/// for optional settings and "Custom value..." when `allow_custom`), or
/// directly a one-line text dialog when there are no choices. A value is only
/// stored after Enter in the dialog and a passing check_value().
// The empty initializers let callers use designated initializers that skip
// members without GCC's -Wmissing-field-initializers warning.
// NOLINTBEGIN(readability-redundant-member-init)
struct ValueSetting
{
    /// @brief Name shown in the row.
    std::string label{};
    /// @brief Dialog banner.
    std::string title{};
    /// @brief Edited value; must outlive the setting.
    std::string *value = nullptr;
    /// @brief Shown as "(text)" for an empty value; empty means a value is required.
    std::string empty_text{};
    /// @brief Explains the empty value in the choice list.
    std::string empty_description{};
    /// @brief Preset values.
    std::vector<ValueChoice> choices{};
    /// @brief Computes the preset values each time they are needed, for lists that change
    ///        while the menu runs (the CPU presets); replaces `choices` when set.
    std::function<std::vector<ValueChoice>()> choices_source{};
    /// @brief Whether any typed value is allowed besides the presets.
    bool allow_custom = true;
    /// @brief One help line shown in the text dialog.
    std::string hint{};
    /// @brief Optional check of a non-empty value.
    ValueValidator validate{};
    /// @brief Runs after a new value is stored.
    std::function<void()> on_change{};
    /// @brief Optional text shown after the value in the row, such as a resolved commit.
    std::function<std::string()> status{};
    /// @brief Optional line shown under the text field for the typed value.
    std::function<std::string(std::string_view)> preview{};
    /// @brief Password row: the text is typed masked, twice, and stored as its crypt hash.
    /// @details The row never shows the value, only whether one is set; the
    /// typed text is hashed by `core::hash_password` and then wiped.
    bool secret = false;
    // NOLINTEND(readability-redundant-member-init)
};

/// @brief Label of the choice that opens the text dialog.
inline constexpr std::string_view kCustomChoiceLabel = "Custom value...";

/// @brief Tells whether a setting opens a choice list (rather than only a text dialog).
/// @param setting Setting.
/// @return True when it has preset values or a `choices_source`.
/// @throws None.
[[nodiscard]] bool has_value_choices(const ValueSetting &setting);

/// @brief Returns a setting's preset values: `choices_source()` when set, else `choices`.
/// @param setting Setting.
/// @return Preset values, without the empty value and "Custom value...".
/// @throws Whatever `setting.choices_source` throws.
[[nodiscard]] std::vector<ValueChoice> preset_value_choices(const ValueSetting &setting);

/// @brief Returns the entries of a setting's choice list, without "Custom value...".
///
/// @details An optional setting (non-empty `empty_text`) gets the empty value
/// first unless a preset already is empty.
///
/// @param setting Setting.
/// @return Choices in display order.
/// @throws None.
[[nodiscard]] std::vector<ValueChoice> value_choices(const ValueSetting &setting);

/// @brief Formats the choice list rows with the values padded to one column.
///
/// @param setting Setting; adds the "Custom value..." row when it allows custom values.
/// @param choices Entries from value_choices().
/// @return One row per choice, then the custom row when allowed.
/// @throws None.
[[nodiscard]] std::vector<std::string>
format_value_choices(const ValueSetting &setting, const std::vector<ValueChoice> &choices);

/// @brief Returns the row to highlight when the choice list opens.
///
/// @param setting Setting with the current value.
/// @param choices Entries from value_choices().
/// @return Index of the current value; the custom row for a value outside the
///         presets when custom values are allowed; otherwise 0.
/// @throws None.
[[nodiscard]] int initial_choice_index(const ValueSetting &setting,
                                       const std::vector<ValueChoice> &choices);

/// @brief Removes leading and trailing spaces and tabs.
/// @param text Typed text.
/// @return Trimmed text.
/// @throws None.
[[nodiscard]] std::string trim_blanks(std::string_view text);

/// @brief Checks a trimmed value before it is stored.
/// @param setting Setting; a required setting rejects the empty value.
/// @param value Trimmed value.
/// @return Error message, or an empty string when the value may be stored.
/// @throws Whatever `setting.validate` throws.
[[nodiscard]] std::string check_value(const ValueSetting &setting, std::string_view value);

/// @brief Validator accepting whole numbers in a range.
/// @param low Smallest value.
/// @param high Largest value.
/// @param what Name used in the error.
/// @return Validator returning an error for other text.
/// @throws None.
[[nodiscard]] ValueValidator number_validator(long long low, long long high, std::string what);

/// @brief Validator accepting only letters, digits, and the given punctuation.
/// @param allowed Punctuation characters allowed besides letters and digits.
/// @param what Name used in the error.
/// @return Validator returning an error for other characters.
/// @throws None.
[[nodiscard]] ValueValidator characters_validator(std::string allowed, std::string what);

/// @brief Validator for a `[books].*_revision` pin (`core::is_valid_book_revision`).
/// @return Validator returning an error for names Git must not see.
/// @throws None.
[[nodiscard]] ValueValidator book_revision_validator();

/// @brief Marks the host's value among presets, or adds it first when missing.
/// @param choices Presets.
/// @param host_value Host value; empty, `C`, and `POSIX` are ignored.
/// @return Presets with the host's value.
/// @throws None.
[[nodiscard]] std::vector<ValueChoice> with_host_value(std::vector<ValueChoice> choices,
                                                       std::string_view host_value);

/// @brief Returns the host's time zone (from the /etc/localtime link), or an empty string.
/// @return Zone name such as `Europe/Budapest`.
/// @throws None.
[[nodiscard]] std::string host_timezone();

/// @brief Returns the host's locale (from LANG), or an empty string.
/// @return Locale such as `hu_HU.UTF-8`.
/// @throws None.
[[nodiscard]] std::string host_locale();
} // namespace alfs::tui
