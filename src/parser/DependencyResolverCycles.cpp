#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DependencyResolverDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;
using namespace detail;

namespace
{
/// @brief Quotes a configure flag as one shell argument.
///
/// @param flag Configure option to quote.
/// @return Single-quoted shell argument with embedded quotes escaped.
/// @throws None.
std::string shell_quote(std::string_view flag)
{
    std::string quoted = "'";
    for (const char character : flag)
    {
        if (character == '\'')
            quoted += "'\\''";
        else
            quoted += character;
    }
    quoted += '\'';
    return quoted;
}

/// @brief Describes one configure invocation found in a command block.
struct ConfigureInvocation
{
    /// @brief Offset of the invocation's first character.
    std::size_t start = std::string::npos;
    /// @brief Tool-specific flag list selected for this invocation.
    const std::vector<std::string> *flags = nullptr;
    /// @brief Whether the invocation is `meson setup`.
    bool meson = false;
};

/// @brief Finds the earliest configure invocation at or after an offset.
///
/// @param command Shell command block to scan.
/// @param from First offset to inspect.
/// @param rule Cycle-break rule supplying tool-specific flag lists.
/// @return The earliest `./configure`, `meson setup`, or CMake configure
///         invocation; `start` is npos when none follows.
/// @throws None.
ConfigureInvocation find_configure_invocation(const std::string &command, std::size_t from,
                                              const CycleBreakRule &rule)
{
    ConfigureInvocation result;
    const auto consider =
        [&](std::size_t position, const std::vector<std::string> &flags, bool is_meson)
    {
        if (position != std::string::npos &&
            (result.start == std::string::npos || position < result.start))
        {
            result.start = position;
            result.flags = &flags;
            result.meson = is_meson;
        }
    };
    consider(command.find("./configure", from), rule.configure_flags, false);
    consider(command.find("meson setup", from), rule.meson_flags, true);
    consider(core::find_cmake_configure_invocation(command, from), rule.cmake_flags, false);
    return result;
}

/// @brief Finds the end of the simple command that starts at an offset.
///
/// @details Honors quotes and backslash-newline continuations and stops
/// at an unquoted newline, `;`, `|`, or `&&`.
///
/// @param command Shell command block.
/// @param start Offset of the invocation.
/// @return Offset of the separator, or the command length.
/// @throws None.
std::size_t find_invocation_boundary(const std::string &command, std::size_t start)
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
            continue;
        if (character == '\n' || character == ';' || character == '|' ||
            (character == '&' && index + 1 < command.size() && command[index + 1] == '&'))
        {
            return index;
        }
    }
    return command.size();
}

/// @brief Places cycle flags inside one configure invocation.
///
/// @details Preserves continued lines, keeps Meson's trailing `..`
/// source argument last, and skips flags that are already present.
///
/// @param command Shell command block containing the invocation.
/// @param invocation Invocation located by find_configure_invocation().
/// @param rule Cycle-break rule supplying the fallback flag list.
/// @return Offset just past the (possibly extended) invocation.
/// @throws None.
std::size_t inject_into_invocation(std::string &command, const ConfigureInvocation &invocation,
                                   const CycleBreakRule &rule)
{
    const std::size_t invocation_start = invocation.start;
    const std::size_t boundary = find_invocation_boundary(command, invocation_start);
    const std::vector<std::string> &flags =
        invocation.flags->empty() ? rule.extra_configure_flags : *invocation.flags;
    if (flags.empty())
        return boundary;

    const std::string_view invocation_command(command.data() + invocation_start,
                                              boundary - invocation_start);
    std::string flags_to_insert;
    for (const std::string &flag : flags)
    {
        const std::string quoted_flag = shell_quote(flag);
        if (invocation_command.find(quoted_flag) != std::string_view::npos)
            continue;
        if (!flags_to_insert.empty())
            flags_to_insert += ' ';
        flags_to_insert += quoted_flag;
    }
    if (flags_to_insert.empty())
        return boundary;

    if (invocation.meson)
    {
        std::size_t source_end = boundary;
        while (source_end > invocation_start &&
               (command[source_end - 1] == ' ' || command[source_end - 1] == '\t' ||
                command[source_end - 1] == '\r' || command[source_end - 1] == '\n'))
        {
            --source_end;
        }
        if (source_end >= invocation_start + 3 && command.compare(source_end - 2, 2, "..") == 0 &&
            (command[source_end - 3] == ' ' || command[source_end - 3] == '\t' ||
             command[source_end - 3] == '\r' || command[source_end - 3] == '\n'))
        {
            command.insert(source_end - 2, flags_to_insert + " ");
            return boundary + flags_to_insert.size() + 1;
        }
    }

    std::size_t insertion = boundary;
    while (insertion > invocation_start &&
           (command[insertion - 1] == ' ' || command[insertion - 1] == '\t' ||
            command[insertion - 1] == '\r'))
    {
        --insertion;
    }
    std::string inserted;
    if (boundary == command.size() && insertion > invocation_start &&
        command[insertion - 1] == '\\')
    {
        inserted = "\n    " + flags_to_insert;
    }
    else
    {
        inserted = " " + flags_to_insert;
    }
    command.insert(insertion, inserted);
    return boundary + inserted.size();
}

/// @brief Applies cycle flags to configure invocations in one command block.
///
/// @param command Shell command block to update in place.
/// @param rule Cycle-break rule supplying tool-specific or fallback flags.
/// @param all_invocations When false, only the first invocation is edited.
/// @return True when the block contains at least one configure invocation.
/// @throws None.
bool inject_configure_flags(std::string &command, const CycleBreakRule &rule, bool all_invocations)
{
    bool found = false;
    std::size_t cursor = 0;
    while (cursor < command.size())
    {
        const ConfigureInvocation invocation = find_configure_invocation(command, cursor, rule);
        if (invocation.start == std::string::npos)
            break;
        found = true;
        cursor = inject_into_invocation(command, invocation, rule);
        if (!all_invocations)
            break;
    }
    return found;
}

/// @brief Adds a rule's configure flags to the configure commands of a pass-1 node.
///
/// @details Only the first configure invocation gets the flags unless the
/// rule's `configure_target` is `all`.
///
/// @param pass1 Pass-1 copy of the `before` node.
/// @param rule Cycle-breaker rule with the flags.
/// @throws None.
void inject_pass1_flags(core::PackageNode &pass1, const CycleBreakRule &rule)
{
    const bool all_invocations = rule.configure_target == "all";
    bool primary_seen = false;
    for (auto &step : pass1.steps)
    {
        for (auto &command : step.commands)
        {
            if (primary_seen && !all_invocations)
            {
                return;
            }
            primary_seen = inject_configure_flags(command, rule, all_invocations) || primary_seen;
        }
    }
}
} // namespace

/// @brief Loads conditional optional-dependency configure rules.
/// @param toml_path Path to the optional flag rules file.
/// @return None.
/// @throws std::runtime_error If the file contains invalid TOML or settings.
void DependencyResolver::load_optional_flag_rules(const std::filesystem::path &toml_path)
{
    optional_flag_rules_ = core::OptionalFlagRules::load_from_file(toml_path);
}

/// @brief Loads the book changes for a system built for another processor.
/// @param toml_path `arch_rules.toml`; a missing file means no rules.
/// @throws std::runtime_error If the file is not valid TOML or a rule is malformed.
void DependencyResolver::load_arch_rules(const std::filesystem::path &toml_path)
{
    arch_rules_ = core::ArchRules::load_from_file(toml_path);
}

/// @brief Loads two-pass dependency rules from a TOML file.
///
/// @param toml_path Path to the cycle-breaker rules file.
/// @return None.
/// @throws std::runtime_error If the rules file cannot be parsed.
void DependencyResolver::load_cycle_breakers(const std::filesystem::path &toml_path)
{
    if (!std::filesystem::exists(toml_path))
        return;

    auto tbl = toml::parse_file(toml_path.string());
    if (auto *arr = tbl["break"].as_array())
    {
        for (const auto &item : *arr)
        {
            if (const auto *t = item.as_table())
            {
                CycleBreakRule rule;
                rule.target = (*t)["target"].value_or("");
                rule.before = (*t)["before"].value_or("");
                rule.pass1_id = (*t)["pass1_id"].value_or("");
                rule.configure_target = (*t)["configure_target"].value_or("primary");
                if (rule.configure_target != "primary" && rule.configure_target != "all")
                    throw std::runtime_error("configure_target must be 'primary' or 'all'");
                const auto read_flags = [&](const char *key, std::vector<std::string> &destination)
                {
                    if (const auto *flags = (*t)[key].as_array())
                    {
                        for (const auto &flag : *flags)
                        {
                            if (auto value = flag.value<std::string>())
                                destination.push_back(*value);
                        }
                    }
                };
                read_flags("configure_flags", rule.configure_flags);
                read_flags("meson_flags", rule.meson_flags);
                read_flags("cmake_flags", rule.cmake_flags);
                read_flags("extra_configure_flags", rule.extra_configure_flags);
                read_flags("via", rule.via);

                if (!rule.target.empty() && !rule.before.empty() && !rule.pass1_id.empty())
                {
                    cycle_rules_.push_back(std::move(rule));
                }
            }
        }
    }
}

/// @brief Applies every cycle-breaker rule whose cycle is active.
/// @throws std::runtime_error If a reference is ambiguous.
void DependencyResolver::Resolution::apply_cycle_breakers()
{
    for (const auto &rule : resolver_.cycle_rules_)
    {
        if (!plan_.nodes.contains(rule.target) || !plan_.nodes.contains(rule.before))
        {
            continue;
        }
        apply_cycle_breaker(rule);
    }
}

/// @brief Tells whether `before` reaches `target` through the rule's `via` chain.
///
/// @details Every link must be an enabled edge (required, or recommended or
/// optional when those classes are enabled), and every `via` node must exist.
///
/// @param rule Cycle-breaker rule whose `before` and `target` nodes exist.
/// @return True when the cycle path is active for the configured classes.
/// @throws std::runtime_error If a reference is ambiguous.
bool DependencyResolver::Resolution::cycle_path_active(const CycleBreakRule &rule) const
{
    std::string from = rule.before;
    for (const std::string &next : rule.via)
    {
        const auto node = plan_.nodes.find(next);
        if (node == plan_.nodes.end() || !references_with_classes(plan_.nodes.at(from), next))
        {
            return false;
        }
        from = next;
    }
    return references_with_classes(plan_.nodes.at(from), rule.target);
}

/// @brief Splits `before` into a reduced pass-1 build that `target` uses instead.
///
/// @details The pass-1 node keeps only the required dependencies of `before`
/// minus its edge into the cycle: the reference to `target`, and with a `via`
/// chain also the one to `via.front()` (whatever its class), so a chain whose
/// first link is required is broken as well. A rule only fires when the cycle is actually active
/// for the configured dependency classes: `before` must reference `target` through an enabled edge
/// (directly, or through the rule's `via` chain), or the rule would schedule a needless reduced
/// pass-1 build. The rewrite only redirects *direct* references from the target to the pass-1 node,
/// so the target must really reference `before` (or an existing pass-1 node); without that edge
/// there is no cycle, and stripping `target` from the pass-1 node would merely build a crippled
/// copy of `before`.
///
/// @param rule Cycle-breaker rule whose nodes both exist.
/// @throws std::runtime_error If a reference is ambiguous.
void DependencyResolver::Resolution::apply_cycle_breaker(const CycleBreakRule &rule)
{
    const bool cycle_active = cycle_path_active(rule);
    const PackageNode &original_target = plan_.nodes.at(rule.target);
    const bool target_needs_before =
        references_with_classes(original_target, rule.before) ||
        (plan_.nodes.contains(rule.pass1_id) &&
         references_node(original_target.dependencies.required, rule.pass1_id,
                         [&](const std::string &dependency)
                         { return resolve_id(dependency, &original_target); }));
    if (!cycle_active || !target_needs_before)
    {
        return;
    }

    PackageNode pass1 =
        plan_.nodes.contains(rule.pass1_id) ? plan_.nodes[rule.pass1_id] : plan_.nodes[rule.before];
    pass1.node_id = rule.pass1_id;
    pass1.pass = 1;

    inject_pass1_flags(pass1, rule);

    // The pass-1 node drops its edge into the cycle: `target` itself, or with a
    // `via` chain the first package of the chain (the edge may be required).
    const std::string &cycle_entry = rule.via.empty() ? rule.target : rule.via.front();
    const PackageNode &before_node = plan_.nodes.at(rule.before);
    const auto enters_cycle = [&](const std::string &dep)
    {
        if (dep == rule.target || dep == cycle_entry)
            return true;
        const std::string resolved = resolve_id(dep, &before_node);
        return resolved == rule.target || resolved == cycle_entry;
    };
    std::erase_if(pass1.dependencies.required, enters_cycle);
    pass1.dependencies.recommended.clear();
    pass1.dependencies.optional.clear();

    plan_.nodes[pass1.node_id] = std::move(pass1);
    auto &target_node = plan_.nodes[rule.target];
    const auto rewrite_to_pass1 = [&](std::vector<std::string> &deps)
    {
        for (auto &dep : deps)
        {
            if (dep == rule.before || resolve_id(dep, &target_node) == rule.before)
            {
                dep = rule.pass1_id;
            }
        }
    };
    rewrite_to_pass1(target_node.dependencies.required);
    rewrite_to_pass1(target_node.dependencies.recommended);
    rewrite_to_pass1(target_node.dependencies.optional);
    active_cycle_splits_.emplace_back(rule.pass1_id, rule.before);
}

} // namespace alfs::parser
