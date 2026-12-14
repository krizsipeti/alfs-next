#pragma once

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace alfs::tui
{

/// @brief What one row of a command form edits.
enum class FormRowKind : std::uint8_t
{
    /// @brief One option (Flag, Choice, Text, Path, Integer, or a List without choices).
    Option,
    /// @brief One choice of a List option with choices, toggled on its own.
    ListChoice,
    /// @brief Folds or unfolds the advanced options.
    AdvancedToggle,
    /// @brief Runs the command.
    Run
};

/// @brief One row of a command form.
struct FormRow
{
    /// @brief What the row edits.
    FormRowKind kind = FormRowKind::Option;
    /// @brief Index of the option in `CommandSpec::options` (Option and ListChoice rows).
    std::size_t option = 0;
    /// @brief Index of the choice in `OptionSpec::choices` (ListChoice rows).
    std::size_t choice = 0;
};

/// @brief Edited option values of one subcommand in the menu, generated from its `CommandSpec`.
///
/// @details Values are kept as option text (see `core::build_command_arguments`):
/// a set Flag is `true`, a List is comma-separated. The form default of an
/// option comes from the loaded `distro.toml` when the option names a
/// `config_key` (see `core::config_option_default`), otherwise from the spec;
/// a value that differs from the form default is "changed" and highlighted.
/// The command line contains only values that differ from the command-line
/// default, so a form default taken from `distro.toml` is still passed on.
/// FTXUI-free; tested in `tests/test_command_spec.cpp`.
class CommandForm
{
public:
    /// @brief Creates a form holding the defaults.
    /// @param spec Subcommand description; must outlive the form.
    /// @param config Loaded configuration the defaults come from.
    /// @param config_path Path of the loaded `distro.toml`.
    /// @throws None.
    CommandForm(const core::CommandSpec &spec, const core::DistroConfig &config,
                const std::string &config_path);

    /// @brief Returns the subcommand description.
    /// @return The spec given to the constructor.
    /// @throws None.
    [[nodiscard]] const core::CommandSpec &spec() const;

    /// @brief Returns the current value text of an option.
    /// @param option Option index.
    /// @return Value text.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] const std::string &value(std::size_t option) const;

    /// @brief Returns the form default of an option.
    /// @param option Option index.
    /// @return Default value text.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] const std::string &default_value(std::size_t option) const;

    /// @brief Tells whether an option's default was taken from `distro.toml`.
    /// @param option Option index.
    /// @return True when the default came from the configuration.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] bool default_from_config(std::size_t option) const;

    /// @brief Tells whether an option's form default was saved with "Save as default".
    /// @param option Option index.
    /// @return True when the default comes from the menu's saved defaults.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] bool default_saved(std::size_t option) const;

    /// @brief Sets the defaults saved for this command and recomputes the form defaults.
    ///
    /// @details A saved default takes precedence over the command-line and
    /// `distro.toml` defaults; an unknown option name is ignored. Values the
    /// user changed are kept, as in `refresh_defaults`.
    ///
    /// @param saved Option name to value text.
    /// @param config Configuration the other defaults come from.
    /// @param config_path Path of the configuration file.
    /// @throws None.
    void set_saved_defaults(std::map<std::string, std::string> saved,
                            const core::DistroConfig &config, const std::string &config_path);

    /// @brief Tells whether an option differs from its form default.
    /// @param option Option index.
    /// @return True when the user changed the value.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] bool changed(std::size_t option) const;

    /// @brief Stores a typed value after checking it.
    /// @param option Option index.
    /// @param text New text; a List is comma- or space-separated.
    /// @return An English error message (the value is then kept), or nothing when stored.
    /// @throws std::out_of_range For an invalid index.
    std::optional<std::string> set_value(std::size_t option, const std::string &text);

    /// @brief Sets or clears a Flag option.
    /// @param option Option index of a Flag.
    /// @throws std::out_of_range For an invalid index.
    void toggle_flag(std::size_t option);

    /// @brief Moves a Choice option to the next or previous choice, wrapping around.
    /// @param option Option index of a Choice.
    /// @param step +1 for the next choice, -1 for the previous one.
    /// @throws std::out_of_range For an invalid index.
    void cycle_choice(std::size_t option, int step);

    /// @brief Adds or removes one choice of a List option, keeping the choices' order.
    /// @param option Option index of a List.
    /// @param choice Choice index.
    /// @throws std::out_of_range For an invalid index.
    void toggle_list_choice(std::size_t option, std::size_t choice);

    /// @brief Tells whether a List option contains one of its choices.
    /// @param option Option index of a List.
    /// @param choice Choice index.
    /// @return True when selected.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] bool list_choice_selected(std::size_t option, std::size_t choice) const;

    /// @brief Restores the form default of one option.
    /// @param option Option index.
    /// @throws std::out_of_range For an invalid index.
    void reset(std::size_t option);

    /// @brief Recomputes the form defaults after the configuration changed.
    ///
    /// @details An option still at its old default follows the new one; a value
    /// the user changed is kept.
    ///
    /// @param config Configuration the defaults come from.
    /// @param config_path Path of the configuration file.
    /// @throws None.
    void refresh_defaults(const core::DistroConfig &config, const std::string &config_path);

    /// @brief Tells whether running the command reads the menu's own `distro.toml`.
    /// @param config_path Path of the menu's configuration file.
    /// @return True when an option with the `config_file` key holds @p config_path.
    /// @throws None.
    [[nodiscard]] bool reads_config_file(const std::string &config_path) const;

    /// @brief Restores every form default.
    /// @throws None.
    void reset_all();

    /// @brief Fills the form from a command line, such as a run from the history.
    ///
    /// @details The inverse of `arguments()`: every option starts at its
    /// command-line default (what an option left off the line meant), then each
    /// `--name value`, `--name=value`, `-x value`, and flag is applied, and
    /// the remaining words fill the positional options in order (a List
    /// positional takes all of them). On an error the form is left unchanged.
    ///
    /// @param arguments Arguments after the subcommand name.
    /// @return An English error message, or nothing when loaded.
    /// @throws None.
    std::optional<std::string> load_arguments(const std::vector<std::string> &arguments);

    /// @brief Folds or unfolds the advanced options.
    /// @throws None.
    void toggle_advanced();

    /// @brief Tells whether the advanced options are shown.
    /// @return True while unfolded.
    /// @throws None.
    [[nodiscard]] bool advanced_shown() const;

    /// @brief Counts the advanced options.
    /// @return Number of options marked advanced.
    /// @throws None.
    [[nodiscard]] std::size_t advanced_count() const;

    /// @brief Lists the rows of the form: common options, the fold row, unfolded advanced
    ///        options, and the Run row.
    /// @return Rows in display order; List options with choices take one row per choice.
    /// @throws None.
    [[nodiscard]] std::vector<FormRow> rows() const;

    /// @brief Returns the first invalid value.
    /// @return An English error message, or nothing when every value is valid.
    /// @throws None.
    [[nodiscard]] std::optional<std::string> validation_error() const;

    /// @brief Tells whether running would pass a dangerous option.
    /// @return True when an option marked dangerous differs from its command-line default.
    /// @throws None.
    [[nodiscard]] bool dangerous() const;

    /// @brief Tells whether the options an option `needs` are set, so the option applies.
    /// @param option Option index.
    /// @return True when it is written to the command line.
    /// @throws std::out_of_range For an invalid index.
    [[nodiscard]] bool applies(std::size_t option) const;

    /// @brief Finds an existing file that running would replace.
    /// @return The value of the first option marked `overwrites` that names an existing path, or
    ///         nothing (also when the command's `dry-run` flag is set).
    /// @throws None.
    [[nodiscard]] std::optional<std::string> existing_output() const;

    /// @brief Builds the subcommand name and its arguments.
    /// @return `{"doctor", "--all"}` and so on.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> arguments() const;

    /// @brief Builds the command line a user would type, for display.
    /// @param program Program name shown first (`alfs-builder`).
    /// @return Shell-quoted command line.
    /// @throws None.
    [[nodiscard]] std::string command_line(const std::string &program) const;

private:
    std::optional<std::string> load_option(const std::vector<std::string> &arguments,
                                           std::size_t &position);
    std::optional<std::string> load_positional(const std::string &word,
                                               std::size_t &next_positional);

    const core::CommandSpec *spec_;
    std::vector<std::string> values_;
    std::vector<std::string> defaults_;
    std::vector<bool> from_config_;
    /// @brief Defaults saved for this command, by option name.
    std::map<std::string, std::string> saved_;
    bool show_advanced_ = false;
};

} // namespace alfs::tui
