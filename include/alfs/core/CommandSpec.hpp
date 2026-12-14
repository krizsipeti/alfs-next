#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Kind of value an `alfs-builder` subcommand option takes.
enum class OptionType : std::uint8_t
{
    /// @brief Switch without a value (`--all`); set or not set.
    Flag,
    /// @brief Free-form text.
    Text,
    /// @brief Whole number, optionally negative.
    Integer,
    /// @brief One value out of `OptionSpec::choices`.
    Choice,
    /// @brief Filesystem path (free-form text that names a file or directory).
    Path,
    /// @brief Repeatable option; the values come from `OptionSpec::choices` when it is not empty.
    List
};

/// @brief Description of one option of a subcommand.
///
/// @details The same description registers the CLI11 option (`src/cli`) and
/// builds the menu form (`src/tui`), so the command line and the menu cannot
/// drift apart.
struct OptionSpec
{
    /// @brief Long name without dashes (`feature` for `--feature`), or the positional's name.
    std::string name;
    /// @brief Single-letter short flag (`c` for `-c`), or `'\0'` for none.
    char short_flag = '\0';
    /// @brief Value kind.
    OptionType type = OptionType::Flag;
    /// @brief Command-line default as text; a List default is comma-separated, a Flag's is empty.
    std::string default_value;
    /// @brief Allowed values of a Choice or List option; empty for any value.
    std::vector<std::string> choices;
    /// @brief One-line description shown in `--help` and in the menu.
    std::string help;
    /// @brief Placeholder of the value in help texts (`PATH`, `NAME`).
    std::string value_name;
    /// @brief `distro.toml` setting the menu takes the default from (see `config_option_default`),
    ///        or empty.
    std::string config_key;
    /// @brief Shown only after "Advanced options" is unfolded in the menu.
    bool advanced = false;
    /// @brief Changes or deletes data; the menu asks for confirmation.
    bool dangerous = false;
    /// @brief Names a file the command replaces; the menu asks before running when it exists
    ///        (unless the command's `dry-run` flag is set).
    bool overwrites = false;
    /// @brief Must be given on the command line.
    bool required = false;
    /// @brief Given without a flag, after all flagged options.
    bool positional = false;
    /// @brief List the menu offers for the value, or empty for free text: `plan-node` picks a
    ///        node of the build plan.
    std::string picker;
};

/// @brief Description of one `alfs-builder` subcommand and its options.
struct CommandSpec
{
    /// @brief Subcommand name (`doctor`).
    std::string name;
    /// @brief One-line summary shown in `--help` and in the menu.
    std::string summary;
    /// @brief Options in display order.
    std::vector<OptionSpec> options;
};

/// @brief Parsed option values of one subcommand, keyed by `OptionSpec::name`.
///
/// @details Every value is stored as text: a set Flag holds `{"true"}`, a
/// List holds one entry per value, any other option holds one entry. An
/// option that was not given holds its default (see `defaults_of`).
class OptionValues
{
public:
    /// @brief Returns the defaults of every option of @p spec.
    /// @param spec Subcommand description.
    /// @return Values holding each option's default; unset flags and empty defaults are absent.
    /// @throws None.
    [[nodiscard]] static OptionValues defaults_of(const CommandSpec &spec);

    /// @brief Replaces the values of one option.
    /// @param name Option name.
    /// @param values New values; empty removes the option.
    /// @throws None.
    void set(const std::string &name, std::vector<std::string> values);

    /// @brief Stores the value of an option given on the command line.
    /// @param name Option name.
    /// @param values Value texts; empty removes the value.
    /// @throws None.
    void set_given(const std::string &name, std::vector<std::string> values);

    /// @brief Tells whether an option was given on the command line (see `set_given`).
    /// @param name Option name.
    /// @return True after `set_given` for @p name.
    /// @throws None.
    [[nodiscard]] bool given(const std::string &name) const;

    /// @brief Tells whether a Flag option is set.
    /// @param name Option name.
    /// @return True when the option holds `true`.
    /// @throws None.
    [[nodiscard]] bool flag(const std::string &name) const;

    /// @brief Returns the single value of an option.
    /// @param name Option name.
    /// @return The first value, or an empty string when absent.
    /// @throws None.
    [[nodiscard]] std::string text(const std::string &name) const;

    /// @brief Returns the value of an Integer option.
    /// @param name Option name.
    /// @param fallback Value returned when the option is absent.
    /// @return The parsed number, or @p fallback.
    /// @throws std::runtime_error If the value is not a whole number.
    [[nodiscard]] int integer(const std::string &name, int fallback) const;

    /// @brief Returns every value of an option.
    /// @param name Option name.
    /// @return The values; empty when absent.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> list(const std::string &name) const;

private:
    std::map<std::string, std::vector<std::string>> values_;
    std::set<std::string> given_;
};

/// @brief Splits a comma- or space-separated list into trimmed, non-empty entries.
/// @param text List text such as `core, overlay`.
/// @return Entries in order.
/// @throws None.
[[nodiscard]] std::vector<std::string> split_option_list(std::string_view text);

/// @brief Checks one value against an option's type and choices.
/// @param option Option description.
/// @param value Value as text (a List value is one entry).
/// @return An English error message, or nothing when the value is valid.
/// @throws None.
[[nodiscard]] std::optional<std::string> validate_option_value(const OptionSpec &option,
                                                               std::string_view value);

/// @brief Builds the arguments after the subcommand name for the given values.
///
/// @details An option is written only when it differs from its command-line
/// default, or when it is required; a Flag is written as `--name`, a List as
/// `--name a,b` (an emptied List is left out), positionals last in spec order. The
/// value texts are aligned with `spec.options`; a Flag is set by `true`, a
/// List is comma- or space-separated.
///
/// @param spec Subcommand description.
/// @param texts One value text per option of @p spec.
/// @return Arguments, without the program and subcommand names.
/// @throws std::invalid_argument If @p texts does not have one entry per option.
[[nodiscard]] std::vector<std::string>
build_command_arguments(const CommandSpec &spec, const std::vector<std::string> &texts);

/// @brief Quotes one word for a POSIX shell, leaving safe words unchanged.
/// @param word Word to quote.
/// @return @p word, or @p word in single quotes with embedded quotes escaped.
/// @throws None.
[[nodiscard]] std::string shell_quote(std::string_view word);

/// @brief Joins an argument vector into a command line a POSIX shell runs unchanged.
/// @param argv Program and arguments.
/// @return Space-separated, shell-quoted words.
/// @throws None.
[[nodiscard]] std::string format_command_line(const std::vector<std::string> &argv);

/// @brief Formats the `--long`/`-s,--long` name CLI11 registers for an option.
/// @param option Option description.
/// @return `-c,--config`, `--all`, or the bare positional name.
/// @throws None.
[[nodiscard]] std::string cli_option_names(const OptionSpec &option);

} // namespace alfs::core
