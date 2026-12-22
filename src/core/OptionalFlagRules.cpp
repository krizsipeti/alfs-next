#include "alfs/core/OptionalFlagRules.hpp"

#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ShellText.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief Reads a string-array property when present.
/// @param table TOML rule table.
/// @param key Property name.
/// @return Array values, ignoring non-string entries.
/// @throws None.
std::vector<std::string> read_flags(const toml::table &table, const char *key)
{
    std::vector<std::string> result;
    if (const auto *array = table[key].as_array())
        for (const auto &item : *array)
            if (auto value = item.value<std::string>())
                result.push_back(*value);
    return result;
}

/// @brief Finds the next shell command boundary outside quotes and continuations.
/// @param command Full shell command text.
/// @param start First character to inspect.
/// @return Position of the next separator, or the command length.
/// @throws None.
std::size_t find_command_boundary(const std::string &command, std::size_t start)
{
    bool single_quoted = false;
    bool double_quoted = false;
    bool escaped = false;
    for (std::size_t index = start; index < command.size(); ++index)
    {
        const char character = command[index];
        if (escaped)
        {
            escaped = false;
            continue;
        }
        if (character == '\\' && !single_quoted)
        {
            if (index + 1 < command.size() && command[index + 1] == '\n')
            {
                ++index;
                continue;
            }
            if (index + 2 < command.size() && command[index + 1] == '\r' &&
                command[index + 2] == '\n')
            {
                index += 2;
                continue;
            }
            escaped = true;
            continue;
        }
        if (character == '\'' && !double_quoted)
        {
            single_quoted = !single_quoted;
            continue;
        }
        if (character == '"' && !single_quoted)
        {
            double_quoted = !double_quoted;
            continue;
        }
        if (single_quoted || double_quoted)
        {
            continue;
        }
        if (character == '\n' || character == ';' ||
            (character == '&' && index + 1 < command.size() && command[index + 1] == '&'))
        {
            return index;
        }
    }
    return command.size();
}

/// @brief Extracts Meson define assignments from rule flag strings.
/// @param flags Rule flags which may contain attached or separated -D options.
/// @return Ordered key/value assignments found in the flags.
/// @throws None.
std::vector<std::pair<std::string, std::string>>
meson_definitions(const std::vector<std::string> &flags)
{
    std::vector<std::pair<std::string, std::string>> definitions;
    for (const auto &flag_string : flags)
    {
        std::size_t cursor = 0;
        while (cursor < flag_string.size())
        {
            while (cursor < flag_string.size() &&
                   std::isspace(static_cast<unsigned char>(flag_string[cursor])) != 0)
            {
                ++cursor;
            }
            const std::size_t token_start = cursor;
            while (cursor < flag_string.size() &&
                   std::isspace(static_cast<unsigned char>(flag_string[cursor])) == 0)
            {
                ++cursor;
            }
            if (token_start == cursor)
            {
                continue;
            }
            const std::string_view token(flag_string.data() + token_start, cursor - token_start);
            std::string_view assignment;
            if (token == "-D")
            {
                while (cursor < flag_string.size() &&
                       std::isspace(static_cast<unsigned char>(flag_string[cursor])) != 0)
                {
                    ++cursor;
                }
                const std::size_t value_start = cursor;
                while (cursor < flag_string.size() &&
                       std::isspace(static_cast<unsigned char>(flag_string[cursor])) == 0)
                {
                    ++cursor;
                }
                assignment =
                    std::string_view(flag_string.data() + value_start, cursor - value_start);
            }
            else if (token.starts_with("-D"))
            {
                assignment = token.substr(2);
            }
            const std::size_t equals = assignment.find('=');
            if (equals != std::string_view::npos && equals > 0)
            {
                definitions.emplace_back(std::string(assignment.substr(0, equals)),
                                         std::string(assignment.substr(equals + 1)));
            }
        }
    }
    return definitions;
}

/// @brief Replaces matching Meson define values in a configure command segment.
/// @param command Full shell command text to update.
/// @param begin First character of the segment.
/// @param end One past the segment's final character.
/// @param definitions Rule key/value assignments to apply.
/// @return True if at least one existing value was replaced.
/// @throws None.
bool replace_meson_configure_definitions(
    std::string &command, std::size_t begin, std::size_t end,
    const std::vector<std::pair<std::string, std::string>> &definitions)
{
    const std::string_view segment(command.data() + begin, end - begin);
    const std::size_t marker = segment.find("meson configure");
    if (marker == std::string_view::npos)
    {
        return false;
    }
    std::size_t cursor = begin + marker + std::string_view("meson configure").size();
    bool changed = false;
    while (cursor < end)
    {
        if (command.compare(cursor, 2, "-D") != 0 ||
            (cursor > begin && std::isspace(static_cast<unsigned char>(command[cursor - 1])) == 0))
        {
            ++cursor;
            continue;
        }
        std::size_t assignment_start = cursor + 2;
        while (assignment_start < end &&
               std::isspace(static_cast<unsigned char>(command[assignment_start])) != 0)
        {
            ++assignment_start;
        }
        const std::size_t equals = command.find('=', assignment_start);
        if (equals == std::string::npos || equals >= end)
        {
            cursor += 2;
            continue;
        }
        std::string key = command.substr(assignment_start, equals - assignment_start);
        while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back())) != 0)
        {
            key.pop_back();
        }
        std::size_t value_start = equals + 1;
        std::size_t value_end = value_start;
        char quote = '\0';
        if (value_start < end && (command[value_start] == '\'' || command[value_start] == '"'))
        {
            quote = command[value_start];
            ++value_start;
            value_end = value_start;
            while (value_end < end && command[value_end] != quote)
            {
                ++value_end;
            }
        }
        else
        {
            while (value_end < end &&
                   std::isspace(static_cast<unsigned char>(command[value_end])) == 0)
            {
                ++value_end;
            }
        }
        const auto matching = std::ranges::find_if(definitions, [&key](const auto &definition)
                                                   { return definition.first == key; });
        if (!key.empty() && matching != definitions.end())
        {
            command.replace(value_start, value_end - value_start, matching->second);
            const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(matching->second.size()) -
                                         static_cast<std::ptrdiff_t>(value_end - value_start);
            end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(end) + delta);
            cursor = value_start + matching->second.size() + (quote == '\0' ? 0U : 1U);
            changed = true;
        }
        else
        {
            cursor = value_end + (quote == '\0' ? 0U : 1U);
        }
    }
    return changed;
}

/// @brief Rewrites matching Meson definitions in every configure segment of a command.
/// @param command Shell command text to update.
/// @param definitions Rule key/value assignments to apply.
/// @return True if any configure segment changed.
/// @throws None.
bool rewrite_meson_configure(std::string &command,
                             const std::vector<std::pair<std::string, std::string>> &definitions)
{
    if (definitions.empty())
    {
        return false;
    }
    std::vector<std::pair<std::size_t, std::size_t>> segments;
    std::size_t begin = 0;
    while (begin < command.size())
    {
        const std::size_t end = find_command_boundary(command, begin);
        segments.emplace_back(begin, end);
        if (end == command.size())
        {
            break;
        }
        begin = end + 1;
        if (command[end] == '&' && begin < command.size() && command[begin] == '&')
        {
            ++begin;
        }
    }
    bool changed = false;
    for (auto &segment : std::ranges::reverse_view(segments))
    {
        changed = replace_meson_configure_definitions(command, segment.first, segment.second,
                                                      definitions) ||
                  changed;
    }
    return changed;
}

/// @brief Adds configure flags to the first matching command in a shell string.
/// @param command Shell command text to update.
/// @param tool Configure-tool command marker.
/// @param flags Flags to append after the tool invocation.
/// @return True if the command was changed.
/// @throws None.
bool inject(std::string &command, const std::string &tool, const std::vector<std::string> &flags)
{
    if (flags.empty())
    {
        return false;
    }
    const auto pos =
        tool == "cmake" ? find_cmake_configure_invocation(command) : command.find(tool);
    if (pos == std::string::npos)
    {
        return false;
    }
    const std::size_t boundary = find_command_boundary(command, pos);

    std::size_t insert_at = boundary;
    while (insert_at > pos && (command[insert_at - 1] == ' ' || command[insert_at - 1] == '\t' ||
                               command[insert_at - 1] == '\r'))
    {
        --insert_at;
    }

    std::string flags_to_insert;
    for (const auto &flag : flags)
    {
        if (command.substr(pos, insert_at - pos).find(flag) != std::string::npos)
        {
            continue;
        }
        if (!flags_to_insert.empty())
        {
            flags_to_insert += ' ';
        }
        flags_to_insert += flag;
    }
    if (flags_to_insert.empty())
    {
        return false;
    }
    bool before_source_dir = false;
    if (tool == "meson setup")
    {
        std::size_t token_end = insert_at;
        while (token_end > pos &&
               std::isspace(static_cast<unsigned char>(command[token_end - 1])) != 0)
        {
            --token_end;
        }
        if (token_end >= pos + 2 && command.compare(token_end - 2, 2, "..") == 0 &&
            token_end - 2 > pos &&
            std::isspace(static_cast<unsigned char>(command[token_end - 3])) != 0)
        {
            insert_at = token_end - 2;
            before_source_dir = true;
        }
    }

    if (before_source_dir)
    {
        // insert_at points at the trailing `..`, already preceded by blanks.
        command.insert(insert_at, flags_to_insert + " ");
    }
    else if (boundary == command.size() && insert_at > pos && command[insert_at - 1] == '\\')
    {
        // Keep a trailing continuation marker adjacent to the newline it escapes.
        command.insert(insert_at, "\n    " + flags_to_insert);
    }
    else
    {
        command.insert(insert_at, " " + flags_to_insert);
    }
    return true;
}
} // namespace

namespace
{
/// @brief Tells whether one `cmake` argument selects a mode that does not configure.
///
/// @param token Argument as written (quotes are not removed).
/// @return True for `--build`, `--install`, `--open`, `--workflow`, `--find-package`,
///         `--list-presets`, `--version`, `--help` (with `=value` or `--help-*`), `-E`, `-P`.
/// @throws None.
bool is_cmake_non_configure_mode(std::string_view token)
{
    static constexpr std::array<std::string_view, 8> kLongModes = {
        "--build",        "--install",      "--open",    "--workflow",
        "--find-package", "--list-presets", "--version", "--help"};
    if (token == "-E" || token == "-P" || token.starts_with("--help-"))
        return true;
    const std::string_view name = token.substr(0, token.find('='));
    return std::ranges::find(kLongModes, name) != kLongModes.end();
}
} // namespace

bool is_cmake_configure_call(std::string_view command, std::size_t arguments_start)
{
    constexpr std::string_view kCommandEnd = ";|&)`";
    // A bare `cmake` (`cmake && ...`) configures nothing: it needs an argument.
    bool has_argument = false;
    std::size_t index = arguments_start;
    while (index < command.size())
    {
        const char character = command[index];
        if (character == '\\' && index + 1 < command.size() &&
            (command[index + 1] == '\n' || command[index + 1] == '\r'))
        {
            index += 2;
            continue;
        }
        if (character == '\n' || kCommandEnd.find(character) != std::string_view::npos)
            return has_argument;
        if (std::isspace(static_cast<unsigned char>(character)) != 0)
        {
            ++index;
            continue;
        }
        const std::size_t start = index;
        while (index < command.size() &&
               std::isspace(static_cast<unsigned char>(command[index])) == 0 &&
               kCommandEnd.find(command[index]) == std::string_view::npos)
            ++index;
        if (is_cmake_non_configure_mode(command.substr(start, index - start)))
            return false;
        has_argument = true;
    }
    return has_argument;
}

/// @brief Finds the next standalone CMake configure invocation.
/// @param command Shell command text to scan.
/// @param from First offset to inspect.
/// @return Offset of `cmake`, or npos when no configure invocation follows.
/// @throws None.
std::size_t find_cmake_configure_invocation(std::string_view command, std::size_t from)
{
    constexpr std::string_view kWord = "cmake";
    const std::vector<ShellTextKind> kinds = classify_shell_text(command);
    std::size_t position = from;
    while ((position = command.find(kWord, position)) != std::string_view::npos)
    {
        const std::size_t after = position + kWord.size();
        const bool word_start =
            position == 0 ||
            std::string_view(" \t\r\n;&|(`").find(command[position - 1]) != std::string_view::npos;
        const bool word_end =
            after < command.size() && std::isspace(static_cast<unsigned char>(command[after])) != 0;
        if (word_start && word_end && is_command_position(command, kinds, position) &&
            is_cmake_configure_call(command, after))
        {
            return position;
        }
        position = after;
    }
    return std::string_view::npos;
}

/// @brief Parses optional flag entries from a TOML file.
/// @param toml_path TOML file to read.
/// @return Parsed rules, or an empty set if the file is absent.
/// @throws std::runtime_error If a rule has an invalid configure_target.
OptionalFlagRules OptionalFlagRules::load_from_file(const std::filesystem::path &toml_path)
{
    OptionalFlagRules result;
    if (!std::filesystem::exists(toml_path))
        return result;
    const auto document = toml::parse_file(toml_path.string());
    if (const auto *entries = document["require"].as_array())
        for (const auto &entry : *entries)
            if (const auto *table = entry.as_table())
            {
                RequiredDependencyRule rule{.package = (*table)["package"].value_or(""),
                                            .dependency = (*table)["dependency"].value_or(""),
                                            .reason = (*table)["reason"].value_or("")};
                if (rule.package.empty() || rule.dependency.empty())
                    throw std::runtime_error("A [[require]] rule in " + toml_path.string() +
                                             " needs package and dependency");
                result.required_.push_back(std::move(rule));
            }
    if (const auto *entries = document["rule"].as_array())
        for (const auto &entry : *entries)
            if (const auto *table = entry.as_table())
            {
                OptionalFlagRule rule;
                rule.package = (*table)["package"].value_or("");
                rule.match_pass1 = (*table)["match_pass1"].value_or(true);
                rule.when_missing = (*table)["when_missing"].value_or("");
                rule.configure_target = (*table)["configure_target"].value_or("primary");
                if (rule.configure_target != "primary" && rule.configure_target != "all")
                    throw std::runtime_error("configure_target must be 'primary' or 'all'");
                rule.meson_flags = read_flags(*table, "meson_flags");
                rule.configure_flags = read_flags(*table, "configure_flags");
                rule.cmake_flags = read_flags(*table, "cmake_flags");
                result.rules_.push_back(std::move(rule));
            }
    return result;
}

void OptionalFlagRules::require_dependencies(std::map<std::string, PackageNode> &nodes) const
{
    for (const RequiredDependencyRule &rule : required_)
    {
        const auto found = nodes.find(rule.package);
        if (found == nodes.end())
            continue;
        DependencySet &dependencies = found->second.dependencies;
        std::erase(dependencies.recommended, rule.dependency);
        std::erase(dependencies.optional, rule.dependency);
        std::erase(dependencies.runtime_required, rule.dependency);
        std::erase(dependencies.runtime_recommended, rule.dependency);
        std::erase(dependencies.runtime_optional, rule.dependency);
        if (std::ranges::find(dependencies.required, rule.dependency) ==
            dependencies.required.end())
            dependencies.required.push_back(rule.dependency);
    }
}

bool add_configure_flags(std::string &command, const std::vector<std::string> &flags)
{
    return inject(command, "./configure", flags);
}

/// @brief Applies active rules to matching planned nodes without duplicate flags.
/// @param plan Plan to update.
/// @return None.
/// @throws None.
void OptionalFlagRules::apply(BuildPlan &plan) const
{
    for (const auto &rule : rules_)
    {
        if (std::ranges::find(plan.execution_order, rule.when_missing) !=
            plan.execution_order.end())
            continue;
        for (const auto &id : plan.execution_order)
        {
            if (id != rule.package && !(rule.match_pass1 && id == rule.package + "-pass1"))
                continue;
            auto found = plan.nodes.find(id);
            if (found == plan.nodes.end())
                continue;
            // "primary" means the first command that contains a configure
            // invocation, even when that invocation already carries the
            // flags; later commands (for example lib32 rebuilds) are left
            // untouched so a re-applied rule cannot spill over into them.
            bool primary_seen = false;
            for (auto &step : found->second.steps)
            {
                for (auto &command : step.commands)
                {
                    if (primary_seen && rule.configure_target == "primary")
                        break;
                    // Each tool on its own: a block may run ./configure for a
                    // bundled library and cmake for the package. Only a tool
                    // the rule has flags for makes this the primary command.
                    bool has_invocation = false;
                    if (!rule.configure_flags.empty() &&
                        command.find("./configure") != std::string::npos)
                    {
                        (void)inject(command, "./configure", rule.configure_flags);
                        has_invocation = true;
                    }
                    if (!rule.meson_flags.empty() &&
                        command.find("meson setup") != std::string::npos)
                    {
                        (void)inject(command, "meson setup", rule.meson_flags);
                        has_invocation = true;
                    }
                    if (!rule.cmake_flags.empty() &&
                        find_cmake_configure_invocation(command) != std::string::npos)
                    {
                        (void)inject(command, "cmake", rule.cmake_flags);
                        has_invocation = true;
                    }
                    primary_seen = primary_seen || has_invocation;
                }
                if (primary_seen && rule.configure_target == "primary")
                    break;
            }
            const auto definitions = meson_definitions(rule.meson_flags);
            for (auto &step : found->second.steps)
            {
                if (step.role != CommandRole::Build)
                {
                    continue;
                }
                for (auto &command : step.commands)
                {
                    (void)rewrite_meson_configure(command, definitions);
                }
            }
        }
    }
}
} // namespace alfs::core
