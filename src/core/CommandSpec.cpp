#include "alfs/core/CommandSpec.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Parses a whole number.
/// @param text Number text, optionally with a leading minus sign.
/// @return The number, or nothing when @p text is not a whole number in `int` range.
/// @throws None.
std::optional<int> parse_integer(std::string_view text)
{
    int value = 0;
    const char *end = text.data() + text.size();
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): from_chars gets the end.
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (text.empty() || error != std::errc{} || ptr != end)
    {
        return std::nullopt;
    }
    return value;
}

/// @brief Tells whether a word needs no quoting in a POSIX shell.
/// @param word Word to check.
/// @return True for a non-empty word of letters, digits, and `-_./:=+,@%`.
/// @throws None.
bool is_shell_safe(std::string_view word)
{
    constexpr std::string_view kSafePunctuation = "-_./:=+,@%";
    return !word.empty() && std::ranges::all_of(word,
                                                [kSafePunctuation](char character)
                                                {
                                                    const auto byte =
                                                        static_cast<unsigned char>(character);
                                                    return (byte >= '0' && byte <= '9') ||
                                                           (byte >= 'a' && byte <= 'z') ||
                                                           (byte >= 'A' && byte <= 'Z') ||
                                                           kSafePunctuation.find(character) !=
                                                               std::string_view::npos;
                                                });
}

/// @brief Appends the arguments of one flagged option whose value differs from its default.
/// @param option Option description.
/// @param text Value text of the option.
/// @param arguments Argument list to extend.
/// @throws None.
void append_option_arguments(const OptionSpec &option, const std::string &text,
                             std::vector<std::string> &arguments)
{
    const std::string flag = "--" + option.name;
    switch (option.type)
    {
    case OptionType::Flag:
        if (text == "true")
        {
            arguments.push_back(flag);
        }
        break;
    case OptionType::List:
    {
        const std::vector<std::string> entries = split_option_list(text);
        if (entries != split_option_list(option.default_value) && !entries.empty())
        {
            // CLI11 splits List values at commas (see add_spec_subcommand).
            std::string joined;
            for (const std::string &entry : entries)
            {
                joined += (joined.empty() ? "" : ",") + entry;
            }
            arguments.push_back(flag);
            arguments.push_back(joined);
        }
        break;
    }
    default:
        if (!text.empty() && (text != option.default_value || option.required))
        {
            arguments.push_back(flag);
            arguments.push_back(text);
        }
        break;
    }
}
} // namespace

OptionValues OptionValues::defaults_of(const CommandSpec &spec)
{
    OptionValues values;
    for (const OptionSpec &option : spec.options)
    {
        if (option.type == OptionType::List)
        {
            values.set(option.name, split_option_list(option.default_value));
        }
        else if (option.type != OptionType::Flag && !option.default_value.empty())
        {
            values.set(option.name, {option.default_value});
        }
    }
    return values;
}

void OptionValues::set(const std::string &name, std::vector<std::string> values)
{
    if (values.empty())
    {
        values_.erase(name);
        return;
    }
    values_[name] = std::move(values);
}

void OptionValues::set_given(const std::string &name, std::vector<std::string> values)
{
    given_.insert(name);
    set(name, std::move(values));
}

bool OptionValues::given(const std::string &name) const
{
    return given_.contains(name);
}

bool OptionValues::flag(const std::string &name) const
{
    return text(name) == "true";
}

std::string OptionValues::text(const std::string &name) const
{
    const auto found = values_.find(name);
    return found == values_.end() || found->second.empty() ? std::string{} : found->second.front();
}

int OptionValues::integer(const std::string &name, int fallback) const
{
    const std::string value = text(name);
    if (value.empty())
    {
        return fallback;
    }
    const std::optional<int> number = parse_integer(value);
    if (!number)
    {
        throw std::runtime_error("--" + name + " needs a whole number, got '" + value + "'");
    }
    return *number;
}

std::vector<std::string> OptionValues::list(const std::string &name) const
{
    const auto found = values_.find(name);
    return found == values_.end() ? std::vector<std::string>{} : found->second;
}

std::vector<std::string> split_option_list(std::string_view text)
{
    std::vector<std::string> entries;
    std::size_t position = 0;
    while (position < text.size())
    {
        const std::size_t end = text.find_first_of(", \t", position);
        const std::size_t stop = end == std::string_view::npos ? text.size() : end;
        if (stop > position)
        {
            entries.emplace_back(text.substr(position, stop - position));
        }
        position = stop + 1;
    }
    return entries;
}

std::optional<std::string> validate_option_value(const OptionSpec &option, std::string_view value)
{
    if (option.type == OptionType::Integer && !value.empty() && !parse_integer(value))
    {
        return "--" + option.name + " needs a whole number";
    }
    const bool restricted = option.type == OptionType::Choice || option.type == OptionType::List;
    if (restricted && !option.choices.empty() && !value.empty() &&
        std::ranges::find(option.choices, value) == option.choices.end())
    {
        std::string allowed;
        for (const std::string &choice : option.choices)
        {
            allowed += (allowed.empty() ? "" : ", ") + choice;
        }
        return "--" + option.name + " must be one of: " + allowed;
    }
    if (option.required && value.empty())
    {
        return "--" + option.name + " is required";
    }
    return std::nullopt;
}

std::vector<std::string> build_command_arguments(const CommandSpec &spec,
                                                 const std::vector<std::string> &texts)
{
    if (texts.size() != spec.options.size())
    {
        throw std::invalid_argument("build_command_arguments: one value per option of '" +
                                    spec.name + "' is needed");
    }
    std::vector<std::string> arguments;
    std::vector<std::string> positionals;
    for (std::size_t index = 0; index < spec.options.size(); ++index)
    {
        const OptionSpec &option = spec.options[index];
        if (!option_needs_met(spec, index, texts))
        {
            continue;
        }
        if (!option.positional)
        {
            append_option_arguments(option, texts[index], arguments);
        }
        else if (option.type == OptionType::List)
        {
            const std::vector<std::string> entries = split_option_list(texts[index]);
            positionals.insert(positionals.end(), entries.begin(), entries.end());
        }
        else if (!texts[index].empty())
        {
            positionals.push_back(texts[index]);
        }
    }
    arguments.insert(arguments.end(), positionals.begin(), positionals.end());
    return arguments;
}

bool option_is_set(const OptionSpec &option, const std::string &text)
{
    if (option.type == OptionType::Flag)
    {
        return text == "true";
    }
    if (option.type == OptionType::List)
    {
        const std::vector<std::string> entries = split_option_list(text);
        return !entries.empty() && entries != split_option_list(option.default_value);
    }
    return !text.empty() && text != option.default_value;
}

bool option_needs_met(const CommandSpec &spec, std::size_t option,
                      const std::vector<std::string> &texts)
{
    for (const std::string &name : spec.options.at(option).needs)
    {
        const auto found = std::ranges::find(spec.options, name, &OptionSpec::name);
        if (found == spec.options.end())
        {
            throw std::out_of_range("option_needs_met: unknown option --" + name);
        }
        const auto index = static_cast<std::size_t>(found - spec.options.begin());
        if (!option_is_set(*found, texts.at(index)))
        {
            return false;
        }
    }
    return true;
}

std::string shell_quote(std::string_view word)
{
    if (is_shell_safe(word))
    {
        return std::string(word);
    }
    std::string quoted = "'";
    for (const char character : word)
    {
        if (character == '\'')
        {
            quoted += "'\\''";
        }
        else
        {
            quoted += character;
        }
    }
    quoted += '\'';
    return quoted;
}

std::string format_command_line(const std::vector<std::string> &argv)
{
    std::string line;
    for (const std::string &word : argv)
    {
        if (!line.empty())
        {
            line += ' ';
        }
        line += shell_quote(word);
    }
    return line;
}

std::string cli_option_names(const OptionSpec &option)
{
    if (option.positional)
    {
        return option.name;
    }
    std::string names;
    if (option.short_flag != '\0')
    {
        names = std::string("-") + option.short_flag + ",";
    }
    return names + "--" + option.name;
}

} // namespace alfs::core
