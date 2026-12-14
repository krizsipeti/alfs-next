#include "alfs/tui/CommandForm.hpp"

#include "alfs/core/CommandCatalog.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace alfs::tui
{

namespace
{
/// @brief Joins list entries with commas.
/// @param entries Entries.
/// @return `a,b,c`.
/// @throws None.
std::string join_list(const std::vector<std::string> &entries)
{
    std::string text;
    for (const std::string &entry : entries)
    {
        text += (text.empty() ? "" : ",") + entry;
    }
    return text;
}

/// @brief Compares two value texts of one option, ignoring list spacing.
/// @param option Option description.
/// @param left First value text.
/// @param right Second value text.
/// @return True when both mean the same value.
/// @throws None.
bool same_value(const core::OptionSpec &option, const std::string &left, const std::string &right)
{
    if (option.type == core::OptionType::List)
    {
        return core::split_option_list(left) == core::split_option_list(right);
    }
    return left == right;
}
} // namespace

CommandForm::CommandForm(const core::CommandSpec &spec, const core::DistroConfig &config,
                         const std::string &config_path)
    : spec_(&spec)
{
    for (const core::OptionSpec &option : spec.options)
    {
        const std::optional<std::string> configured =
            core::config_option_default(option, config, config_path);
        defaults_.push_back(configured.value_or(option.default_value));
        from_config_.push_back(configured.has_value());
    }
    values_ = defaults_;
}

const core::CommandSpec &CommandForm::spec() const
{
    return *spec_;
}

const std::string &CommandForm::value(std::size_t option) const
{
    return values_.at(option);
}

const std::string &CommandForm::default_value(std::size_t option) const
{
    return defaults_.at(option);
}

bool CommandForm::default_from_config(std::size_t option) const
{
    return from_config_.at(option);
}

bool CommandForm::changed(std::size_t option) const
{
    return !same_value(spec_->options.at(option), values_.at(option), defaults_.at(option));
}

std::optional<std::string> CommandForm::set_value(std::size_t option, const std::string &text)
{
    const core::OptionSpec &spec = spec_->options.at(option);
    if (spec.type == core::OptionType::List)
    {
        const std::vector<std::string> entries = core::split_option_list(text);
        for (const std::string &entry : entries)
        {
            if (std::optional<std::string> error = core::validate_option_value(spec, entry))
            {
                return error;
            }
        }
        values_.at(option) = join_list(entries);
        return std::nullopt;
    }
    if (std::optional<std::string> error = core::validate_option_value(spec, text))
    {
        return error;
    }
    values_.at(option) = text;
    return std::nullopt;
}

void CommandForm::toggle_flag(std::size_t option)
{
    std::string &value = values_.at(option);
    value = value == "true" ? "" : "true";
}

void CommandForm::cycle_choice(std::size_t option, int step)
{
    const std::vector<std::string> &choices = spec_->options.at(option).choices;
    if (choices.empty())
    {
        return;
    }
    std::string &value = values_.at(option);
    const auto found = std::ranges::find(choices, value);
    const auto count = static_cast<long>(choices.size());
    // An unset value starts before the first choice going forward, at it going back.
    const long unset_index = step > 0 ? -1 : 0;
    long index = found == choices.end() ? unset_index : found - choices.begin();
    index = ((index + step) % count + count) % count;
    value = choices.at(static_cast<std::size_t>(index));
}

void CommandForm::toggle_list_choice(std::size_t option, std::size_t choice)
{
    const std::vector<std::string> &choices = spec_->options.at(option).choices;
    const std::string &toggled = choices.at(choice);
    std::vector<std::string> entries = core::split_option_list(values_.at(option));
    const auto found = std::ranges::find(entries, toggled);
    if (found != entries.end())
    {
        entries.erase(found);
    }
    else
    {
        entries.push_back(toggled);
    }
    std::vector<std::string> ordered;
    for (const std::string &candidate : choices)
    {
        if (std::ranges::find(entries, candidate) != entries.end())
        {
            ordered.push_back(candidate);
        }
    }
    values_.at(option) = join_list(ordered);
}

bool CommandForm::list_choice_selected(std::size_t option, std::size_t choice) const
{
    const std::vector<std::string> entries = core::split_option_list(values_.at(option));
    return std::ranges::find(entries, spec_->options.at(option).choices.at(choice)) !=
           entries.end();
}

void CommandForm::reset(std::size_t option)
{
    values_.at(option) = defaults_.at(option);
}

void CommandForm::refresh_defaults(const core::DistroConfig &config, const std::string &config_path)
{
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        const core::OptionSpec &option = spec_->options[index];
        const std::optional<std::string> configured =
            core::config_option_default(option, config, config_path);
        const std::string fresh = configured.value_or(option.default_value);
        if (!changed(index))
        {
            values_[index] = fresh;
        }
        defaults_[index] = fresh;
        from_config_[index] = configured.has_value();
    }
}

bool CommandForm::reads_config_file(const std::string &config_path) const
{
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        if (spec_->options[index].config_key == core::kConfigFileKey &&
            values_[index] == config_path)
        {
            return true;
        }
    }
    return false;
}

void CommandForm::reset_all()
{
    values_ = defaults_;
}

void CommandForm::toggle_advanced()
{
    show_advanced_ = !show_advanced_;
}

bool CommandForm::advanced_shown() const
{
    return show_advanced_;
}

std::size_t CommandForm::advanced_count() const
{
    return static_cast<std::size_t>(std::ranges::count_if(
        spec_->options, [](const core::OptionSpec &option) { return option.advanced; }));
}

std::vector<FormRow> CommandForm::rows() const
{
    std::vector<FormRow> rows;
    const auto append_options = [this, &rows](bool advanced)
    {
        for (std::size_t index = 0; index < spec_->options.size(); ++index)
        {
            const core::OptionSpec &option = spec_->options[index];
            if (option.advanced != advanced)
            {
                continue;
            }
            if (option.type == core::OptionType::List && !option.choices.empty())
            {
                for (std::size_t choice = 0; choice < option.choices.size(); ++choice)
                {
                    rows.push_back({FormRowKind::ListChoice, index, choice});
                }
                continue;
            }
            rows.push_back({FormRowKind::Option, index, 0});
        }
    };
    append_options(false);
    if (advanced_count() > 0)
    {
        rows.push_back({FormRowKind::AdvancedToggle, 0, 0});
        if (show_advanced_)
        {
            append_options(true);
        }
    }
    rows.push_back({FormRowKind::Run, 0, 0});
    return rows;
}

std::optional<std::string> CommandForm::validation_error() const
{
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        const core::OptionSpec &option = spec_->options[index];
        const std::vector<std::string> entries = option.type == core::OptionType::List
                                                     ? core::split_option_list(values_[index])
                                                     : std::vector<std::string>{values_[index]};
        for (const std::string &entry : entries)
        {
            if (std::optional<std::string> error = core::validate_option_value(option, entry))
            {
                return error;
            }
        }
        if (option.required && entries.empty() && applies(index))
        {
            return "--" + option.name + " is required";
        }
        if (!core::option_is_set(option, values_[index]) || !applies(index))
        {
            continue;
        }
        for (const std::string &name : option.excludes)
        {
            const auto other = std::ranges::find(spec_->options, name, &core::OptionSpec::name);
            if (other != spec_->options.end() &&
                core::option_is_set(
                    *other, values_[static_cast<std::size_t>(other - spec_->options.begin())]))
            {
                return "--" + option.name + " cannot be used with --" + name;
            }
        }
    }
    return std::nullopt;
}

bool CommandForm::applies(std::size_t option) const
{
    return core::option_needs_met(*spec_, option, values_);
}

bool CommandForm::dangerous() const
{
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        const core::OptionSpec &option = spec_->options[index];
        if (option.dangerous && !same_value(option, values_[index], option.default_value))
        {
            return true;
        }
    }
    return false;
}

std::optional<std::string> CommandForm::existing_output() const
{
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        const core::OptionSpec &option = spec_->options[index];
        if (option.name == "dry-run" && values_[index] == "true")
        {
            return std::nullopt;
        }
    }
    for (std::size_t index = 0; index < spec_->options.size(); ++index)
    {
        std::error_code error;
        if (spec_->options[index].overwrites && !values_[index].empty() &&
            std::filesystem::exists(values_[index], error))
        {
            return values_[index];
        }
    }
    return std::nullopt;
}

std::vector<std::string> CommandForm::arguments() const
{
    std::vector<std::string> arguments = {spec_->name};
    const std::vector<std::string> options = core::build_command_arguments(*spec_, values_);
    arguments.insert(arguments.end(), options.begin(), options.end());
    return arguments;
}

std::string CommandForm::command_line(const std::string &program) const
{
    std::vector<std::string> argv = arguments();
    argv.insert(argv.begin(), program);
    return core::format_command_line(argv);
}

} // namespace alfs::tui
