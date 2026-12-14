#include "SpecOptions.hpp"

#include <string>
#include <vector>

namespace alfs::cli
{

namespace
{
/// @brief Registers one option of a spec on a subcommand.
/// @param command Subcommand to extend.
/// @param option Option description.
/// @param values Receives the parsed value texts.
/// @return The CLI11 option.
/// @throws CLI::Error If the option definition is invalid.
CLI::Option *add_spec_option(CLI::App &command, const core::OptionSpec &option,
                             const std::shared_ptr<core::OptionValues> &values)
{
    const std::string names = core::cli_option_names(option);
    const std::string &name = option.name;
    switch (option.type)
    {
    case core::OptionType::Flag:
        return command.add_flag_callback(
            names, [values, name] { values->set_given(name, {"true"}); }, option.help);
    case core::OptionType::List:
        return command
            .add_option_function<std::vector<std::string>>(
                names, [values, name](const std::vector<std::string> &given)
                { values->set_given(name, given); }, option.help)
            ->delimiter(',');
    case core::OptionType::Integer:
        return command.add_option_function<int>(
            names, [values, name](const int &given)
            { values->set_given(name, {std::to_string(given)}); }, option.help);
    default:
        return command.add_option_function<std::string>(
            names, [values, name](const std::string &given) { values->set_given(name, {given}); },
            option.help);
    }
}
} // namespace

CLI::App *add_spec_subcommand(CLI::App &app, const core::CommandSpec &spec,
                              const std::shared_ptr<core::OptionValues> &values)
{
    *values = core::OptionValues::defaults_of(spec);
    CLI::App *command = app.add_subcommand(spec.name, spec.summary);
    for (const core::OptionSpec &option : spec.options)
    {
        CLI::Option *registered = add_spec_option(*command, option, values);
        if (!option.value_name.empty() && option.type != core::OptionType::Flag)
        {
            registered->type_name(option.value_name);
        }
        if (!option.default_value.empty())
        {
            registered->default_str(option.default_value);
        }
        if (!option.choices.empty())
        {
            registered->check(CLI::IsMember(option.choices));
        }
        if (option.required)
        {
            registered->required();
        }
    }
    return command;
}

} // namespace alfs::cli
