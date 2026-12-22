#include "alfs/core/ArchRules.hpp"

#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/OptionalFlagRules.hpp"
#include "alfs/core/ShellText.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <stdexcept>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief The forms of a machine-name query that replace_machine_name() replaces.
constexpr std::array<std::string_view, 2> kMachineQueries = {"$(uname -m)", "`uname -m`"};

/// @brief Placeholders a flag or replacement text may hold, without braces.
constexpr std::array<std::string_view, 5> kPlaceholders = {"arch", "march", "mtune", "gcc_march",
                                                           "gcc_mtune"};

/// @brief Tells whether a quoted byte is inside double quotes, where the shell
///        still runs command substitutions.
///
/// @details Walks the run of quoted bytes that holds @p position from its start:
/// classify_shell_text() marks single-quoted and double-quoted strings and
/// backslash escapes (the backslash included) as quoted, so the run is a
/// sequence of them.
///
/// @param text Command block.
/// @param kinds Result of classify_shell_text() for @p text.
/// @param position Offset of a quoted byte.
/// @return True when the byte is inside double quotes and not escaped.
/// @throws None.
bool inside_double_quotes(std::string_view text, const std::vector<ShellTextKind> &kinds,
                          std::size_t position)
{
    std::size_t start = position;
    while (start > 0 && kinds[start - 1] == ShellTextKind::Quoted)
        --start;
    char quote = '\0';
    std::size_t index = start;
    while (index < position)
    {
        const char character = text[index];
        if (quote != '\'' && character == '\\')
        {
            index += 2;
            continue;
        }
        if (quote == '\0' && (character == '"' || character == '\''))
            quote = character;
        else if (character == quote)
            quote = '\0';
        ++index;
    }
    return index == position && quote == '"';
}

/// @brief Joins names with a comma and a space.
/// @param names Names to join.
/// @return The joined text.
/// @throws std::bad_alloc If the text cannot be allocated.
std::string join_names(const std::vector<std::string> &names)
{
    std::string text;
    for (const std::string &name : names)
        text += (text.empty() ? "" : ", ") + name;
    return text;
}

/// @brief Rejects keys a rules table does not know.
/// @param table Rules table.
/// @param known Keys it may hold.
/// @param label Table name for messages.
/// @throws std::runtime_error If @p table holds another key.
void require_known_keys(const toml::table &table, std::initializer_list<std::string_view> known,
                        const std::string &label)
{
    for (const auto &[key, value] : table)
    {
        if (std::ranges::find(known, key.str()) == known.end())
            throw std::runtime_error(label + ": unknown key '" + std::string(key.str()) + "'");
    }
}

/// @brief Reads a non-empty string.
/// @param table Rules table.
/// @param key Key to read.
/// @param label Table name for messages.
/// @return The string.
/// @throws std::runtime_error If the key is missing, not a string, or empty.
std::string read_text(const toml::table &table, std::string_view key, const std::string &label)
{
    const std::optional<std::string> value = table[key].value<std::string>();
    if (!value || value->empty())
        throw std::runtime_error(label + ": " + std::string(key) + " must be a non-empty string");
    return *value;
}

/// @brief Reads a non-empty array of non-empty strings.
/// @param table Rules table.
/// @param key Key to read.
/// @param label Table name for messages.
/// @return The strings in file order.
/// @throws std::runtime_error If the key is missing, empty, or holds anything but
///         non-empty strings.
std::vector<std::string> read_texts(const toml::table &table, std::string_view key,
                                    const std::string &label)
{
    const auto failure = [&]
    {
        return std::runtime_error(label + ": " + std::string(key) +
                                  " must be a non-empty array of non-empty strings");
    };
    const toml::array *array = table[key].as_array();
    if (array == nullptr || array->empty())
        throw failure();
    std::vector<std::string> values;
    for (const toml::node &item : *array)
    {
        const std::optional<std::string> value = item.value<std::string>();
        if (!value || value->empty())
            throw failure();
        values.push_back(*value);
    }
    return values;
}

/// @brief Reads the package node IDs a rule names.
/// @param table Rules table.
/// @param label Table name for messages.
/// @return The node IDs.
/// @throws std::runtime_error If `packages` is malformed or an entry is not a node ID.
std::vector<std::string> read_packages(const toml::table &table, const std::string &label)
{
    std::vector<std::string> packages = read_texts(table, "packages", label);
    for (const std::string &package : packages)
    {
        if (package.find(':') == std::string::npos)
            throw std::runtime_error(std::format(
                "{}: '{}' is not a package node ID such as lfs:ch-system-gcc", label, package));
    }
    return packages;
}

/// @brief Reads the target architectures a rule names.
/// @param table Rules table.
/// @param label Table name for messages.
/// @param required True for `[[only]]`, which needs `archs`; the other rules may leave it out.
/// @return The architectures in file order; empty when an optional `archs` is missing.
/// @throws std::runtime_error If `archs` is required but missing, malformed, or names an
///         architecture alfs-next does not build.
std::vector<std::string> read_archs(const toml::table &table, const std::string &label,
                                    bool required)
{
    if (!required && !table.contains("archs"))
        return {};
    std::vector<std::string> archs = read_texts(table, "archs", label);
    for (const std::string &arch : archs)
    {
        if (!is_cpu_preset_arch(arch))
            throw std::runtime_error(
                std::format("{}: archs entry '{}' is not one of i586, i686, x86_64", label, arch));
    }
    return archs;
}

/// @brief Checks that every `{...}` of a text names a placeholder.
/// @param text Flag or replacement text.
/// @param label Table name for messages.
/// @throws std::runtime_error If a brace is unbalanced or a name is unknown.
void require_known_placeholders(std::string_view text, const std::string &label)
{
    for (std::size_t open = text.find_first_of("{}"); open != std::string_view::npos;
         open = text.find_first_of("{}", open + 1))
    {
        const std::size_t close = text[open] == '{' ? text.find('}', open) : std::string_view::npos;
        if (close == std::string_view::npos)
            throw std::runtime_error(label + ": '" + std::string(text) +
                                     "' has an unbalanced brace");
        if (std::ranges::find(kPlaceholders, text.substr(open + 1, close - open - 1)) ==
            kPlaceholders.end())
            throw std::runtime_error(label + ": '" + std::string(text) +
                                     "' holds an unknown placeholder; use {arch}, {march}, "
                                     "{mtune}, {gcc_march}, or {gcc_mtune}");
        open = close;
    }
}

/// @brief Reads the array of tables under a top-level key.
/// @param document Rules document.
/// @param key Top-level key, such as `configure`.
/// @param file Rules file for messages.
/// @return The tables; empty when the key is missing.
/// @throws std::runtime_error If the key holds anything but tables.
std::vector<const toml::table *> rule_tables(const toml::table &document, std::string_view key,
                                             const std::filesystem::path &file)
{
    std::vector<const toml::table *> tables;
    const toml::node_view<const toml::node> node = document[key];
    if (!node)
        return tables;
    const toml::array *array = node.as_array();
    if (array == nullptr)
        throw std::runtime_error(file.string() + ": " + std::string(key) +
                                 " must be written as [[" + std::string(key) + "]] tables");
    for (const toml::node &item : *array)
    {
        const toml::table *table = item.as_table();
        if (table == nullptr)
            throw std::runtime_error(file.string() + ": " + std::string(key) +
                                     " must be written as [[" + std::string(key) + "]] tables");
        tables.push_back(table);
    }
    return tables;
}

/// @brief Parses a rules file.
/// @param file TOML file.
/// @return Its document.
/// @throws std::runtime_error If the file cannot be read or is not valid TOML.
toml::table parse_rules_file(const std::filesystem::path &file)
{
    try
    {
        return toml::parse_file(file.string());
    }
    catch (const toml::parse_error &error)
    {
        throw std::runtime_error("Unable to read arch rules " + file.string() + ": " +
                                 std::string(error.description()) + " (line " +
                                 std::to_string(error.source().begin.line) + ")");
    }
}

/// @brief Reads `[gcc_configure_names]`.
/// @param document Rules document.
/// @param file Rules file for messages.
/// @return The names GCC's configure does not take, mapped to names it takes.
/// @throws std::runtime_error If the key is not a table of non-empty strings.
std::map<std::string, std::string, std::less<>>
read_gcc_configure_names(const toml::table &document, const std::filesystem::path &file)
{
    std::map<std::string, std::string, std::less<>> names;
    const toml::node_view<const toml::node> node = document["gcc_configure_names"];
    if (!node)
        return names;
    const std::string label = file.string() + ": [gcc_configure_names]";
    const toml::table *table = node.as_table();
    if (table == nullptr)
        throw std::runtime_error(label + " must be a table");
    for (const auto &[name, value] : *table)
    {
        const std::optional<std::string> text = value.value<std::string>();
        if (!text || text->empty())
            throw std::runtime_error(label + ": " + std::string(name.str()) +
                                     " must name a processor");
        names.emplace(std::string(name.str()), *text);
    }
    return names;
}

/// @brief Tells whether a rule names a package.
/// @param packages Node IDs of the rule.
/// @param id Node ID of a planned package.
/// @return True when @p id is one of @p packages.
/// @throws None.
bool names_package(const std::vector<std::string> &packages, std::string_view id)
{
    return std::ranges::find(packages, id) != packages.end();
}

/// @brief Tells whether a `[[configure]]` or `[[replace]]` rule applies to a target.
/// @param archs Target architectures of the rule; empty for every one.
/// @param target Processor the plan builds for.
/// @return True when @p archs is empty or names the target's architecture.
/// @throws None.
bool applies_to_arch(const std::vector<std::string> &archs, const ArchTarget &target)
{
    return archs.empty() || std::ranges::find(archs, target.arch) != archs.end();
}
} // namespace

bool ArchTarget::is_cross() const
{
    return !cpu.empty() || arch != "x86_64";
}

ArchTarget make_arch_target(std::string_view arch, const CpuPreset *cpu)
{
    ArchTarget target;
    target.arch = std::string(arch);
    if (cpu != nullptr)
    {
        target.cpu = cpu->id;
        target.march = cpu->march;
        target.mtune = cpu->mtune;
    }
    else if (arch != "x86_64")
    {
        target.march = std::string(arch);
    }
    return target;
}

std::string target_arch_problem(std::string_view profile, std::string_view arch)
{
    if (!is_cpu_preset_arch(arch))
        return "Target architecture '" + std::string(arch) +
               "' is not supported; use x86_64, i686, or i586.";
    if (arch != "x86_64" && profile_uses_mlfs_base(profile))
        return "Target architecture " + std::string(arch) +
               " needs a profile on the LFS base book (lfs, blfs-lfs, or slfs-lfs): the " +
               std::string(profile) + " profile builds on MLFS, which is x86_64 only.";
    return {};
}

std::string replace_machine_name(std::string_view commands, std::string_view machine)
{
    if (commands.find("uname -m") == std::string_view::npos)
        return std::string(commands);
    const std::vector<ShellTextKind> kinds = classify_shell_text(commands);
    std::string result;
    std::size_t copied = 0;
    for (std::size_t index = 0; index < commands.size(); ++index)
    {
        const auto *const query =
            std::ranges::find_if(kMachineQueries, [&](std::string_view form)
                                 { return commands.substr(index).starts_with(form); });
        if (query == kMachineQueries.end())
            continue;
        const bool runs =
            kinds[index] == ShellTextKind::Code ||
            (kinds[index] == ShellTextKind::Quoted && inside_double_quotes(commands, kinds, index));
        if (!runs)
            continue;
        result.append(commands.substr(copied, index - copied));
        result.append(machine);
        index += query->size() - 1;
        copied = index + 1;
    }
    result.append(commands.substr(copied));
    return result;
}

ArchRules ArchRules::load_from_file(const std::filesystem::path &toml_path)
{
    ArchRules rules;
    std::error_code error;
    if (!std::filesystem::exists(toml_path, error))
        return rules;
    const toml::table document = parse_rules_file(toml_path);
    const std::string file = toml_path.string();
    require_known_keys(document, {"configure", "replace", "only", "gcc_configure_names"}, file);

    std::size_t number = 0;
    for (const toml::table *table : rule_tables(document, "configure", toml_path))
    {
        const std::string label = file + ": [[configure]] " + std::to_string(++number);
        require_known_keys(*table, {"packages", "archs", "flags"}, label);
        ConfigureRule rule{.packages = read_packages(*table, label),
                           .archs = read_archs(*table, label, false),
                           .flags = read_texts(*table, "flags", label)};
        for (const std::string &flag : rule.flags)
            require_known_placeholders(flag, label);
        rules.configure_.push_back(std::move(rule));
    }
    number = 0;
    for (const toml::table *table : rule_tables(document, "replace", toml_path))
    {
        const std::string label = file + ": [[replace]] " + std::to_string(++number);
        require_known_keys(*table, {"packages", "archs", "old", "new"}, label);
        const std::optional<std::string> new_text = (*table)["new"].value<std::string>();
        if (!new_text)
            throw std::runtime_error(label + ": new must be a string");
        ReplaceRule rule{.packages = read_packages(*table, label),
                         .archs = read_archs(*table, label, false),
                         .old_text = read_text(*table, "old", label),
                         .new_text = *new_text};
        require_known_placeholders(rule.new_text, label);
        rules.replace_.push_back(std::move(rule));
    }
    number = 0;
    for (const toml::table *table : rule_tables(document, "only", toml_path))
    {
        const std::string label = file + ": [[only]] " + std::to_string(++number);
        require_known_keys(*table, {"packages", "archs", "reason"}, label);
        OnlyRule rule{.packages = read_packages(*table, label),
                      .archs = read_archs(*table, label, true),
                      .reason = read_text(*table, "reason", label)};
        rules.only_.push_back(std::move(rule));
    }
    rules.gcc_configure_names_ = read_gcc_configure_names(document, toml_path);
    return rules;
}

std::string ArchRules::unsupported_reason(std::string_view node_id, const ArchTarget &target) const
{
    for (const OnlyRule &rule : only_)
    {
        if (names_package(rule.packages, node_id) && !names_package(rule.archs, target.arch))
            return "builds only for " + join_names(rule.archs) + ", not for target_arch " +
                   target.arch + ": " + rule.reason;
    }
    return {};
}

bool ArchRules::restricts(const ArchTarget &target) const
{
    return std::ranges::any_of(only_, [&](const OnlyRule &rule)
                               { return !names_package(rule.archs, target.arch); });
}

std::optional<std::string> ArchRules::expand(std::string_view text, const ArchTarget &target) const
{
    const auto gcc_name = [&](const std::string &name)
    {
        const auto found = gcc_configure_names_.find(name);
        return found == gcc_configure_names_.end() ? name : found->second;
    };
    std::string result;
    std::size_t position = 0;
    for (std::size_t open = text.find('{'); open != std::string_view::npos;
         open = text.find('{', position))
    {
        const std::size_t close = text.find('}', open);
        const std::string_view name = text.substr(open + 1, close - open - 1);
        const std::string value = name == "arch"        ? target.arch
                                  : name == "march"     ? target.march
                                  : name == "mtune"     ? target.mtune
                                  : name == "gcc_march" ? gcc_name(target.march)
                                                        : gcc_name(target.mtune);
        if (value.empty())
            return std::nullopt;
        result.append(text.substr(position, open - position));
        result.append(value);
        position = close + 1;
    }
    result.append(text.substr(position));
    return result;
}

void ArchRules::apply_configure(PackageNode &node, const ConfigureRule &rule,
                                const ArchTarget &target, std::vector<std::string> &warnings) const
{
    std::vector<std::string> flags;
    for (const std::string &flag : rule.flags)
    {
        if (std::optional<std::string> filled = expand(flag, target))
            flags.push_back(std::move(*filled));
    }
    if (flags.empty())
        return;
    for (BuildStep &step : node.steps)
    {
        for (std::string &command : step.commands)
        {
            if (command.find("./configure") != std::string::npos)
            {
                (void)add_configure_flags(command, flags);
                return;
            }
        }
    }
    warnings.push_back("arch_rules.toml: " + node.node_id + " has no ./configure call for " +
                       join_names(flags) + "; check the rule against the book");
}

void ArchRules::apply_replace(PackageNode &node, const ReplaceRule &rule, const ArchTarget &target,
                              std::vector<std::string> &warnings) const
{
    const std::optional<std::string> replacement = expand(rule.new_text, target);
    if (!replacement)
        return;
    // Text already replaced (a second apply) counts as found.
    bool found = false;
    for (BuildStep &step : node.steps)
    {
        for (std::string &command : step.commands)
        {
            for (std::size_t at = command.find(rule.old_text); at != std::string::npos;
                 at = command.find(rule.old_text, at + replacement->size()))
            {
                command.replace(at, rule.old_text.size(), *replacement);
                found = true;
            }
            found =
                found || (!replacement->empty() && command.find(*replacement) != std::string::npos);
        }
    }
    if (!found)
        warnings.push_back("arch_rules.toml: " + node.node_id + " has no '" + rule.old_text +
                           "' to replace; check the rule against the book");
}

void ArchRules::apply(BuildPlan &plan, const ArchTarget &target) const
{
    if (!target.is_cross())
        return;
    for (const std::string &id : plan.execution_order)
    {
        const auto found = plan.nodes.find(id);
        if (found == plan.nodes.end())
            continue;
        PackageNode &node = found->second;
        if (target.arch != "x86_64" && node.context == ExecContext::HostCrossUser)
        {
            for (BuildStep &step : node.steps)
            {
                for (std::string &command : step.commands)
                    command = replace_machine_name(command, target.arch);
            }
        }
        for (const ConfigureRule &rule : configure_)
        {
            if (names_package(rule.packages, id) && applies_to_arch(rule.archs, target))
                apply_configure(node, rule, target, plan.warnings);
        }
        for (const ReplaceRule &rule : replace_)
        {
            if (names_package(rule.packages, id) && applies_to_arch(rule.archs, target))
                apply_replace(node, rule, target, plan.warnings);
        }
    }
}
} // namespace alfs::core
