#include "alfs/parser/DependencyResolver.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"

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

namespace alfs::parser
{
namespace
{
/// @brief Identifies the virtual mail-provider dependency in all supported forms.
///
/// @param reference Dependency reference extracted from a book.
/// @return True when the reference names the virtual server-mail section.
/// @throws None.
bool is_server_mail_reference(std::string_view reference)
{
    return reference == "server-mail" || reference == "blfs:server-mail" ||
           reference == "glfs:server-mail" || reference == "slfs:server-mail";
}

/// @brief Identifies the virtual graphical-environment dependency in all supported forms.
///
/// @details BLFS links to its "Graphical Environments" chapter
/// (`x-window-system`) where a package needs an X server; the chapter itself
/// has no commands.
///
/// @param reference Dependency reference extracted from a book.
/// @return True when the reference names the virtual x-window-system section.
/// @throws None.
bool is_x_window_reference(std::string_view reference)
{
    return reference == "x-window-system" || reference == "blfs:x-window-system" ||
           reference == "glfs:x-window-system" || reference == "slfs:x-window-system";
}

/// @brief Package that provides the virtual x-window-system dependency.
const std::string kXServerProvider = "xorg-server";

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

/// @brief Tests whether a dependency list contains a reference to a node.
///
/// @param dependencies Raw dependency references of one node.
/// @param target Fully qualified node ID to look for.
/// @param resolve Resolver for unqualified references.
/// @return True when any reference resolves to @p target.
/// @throws std::runtime_error If @p resolve throws for an ambiguous reference.
bool references_node(const std::vector<std::string> &dependencies, const std::string &target,
                     const std::function<std::string(const std::string &)> &resolve)
{
    return std::any_of(dependencies.begin(), dependencies.end(), [&](const std::string &dependency)
                       { return dependency == target || resolve(dependency) == target; });
}

/// @brief Detects whether a shell command references an Xorg environment variable.
///
/// @param command Shell command text to inspect.
/// @return True when the command references XORG_PREFIX or XORG_CONFIG.
/// @throws None.
bool command_references_xorg_environment(std::string_view command)
{
    auto references_name = [&](std::string_view name)
    {
        std::size_t position = 0;
        while ((position = command.find(name, position)) != std::string_view::npos)
        {
            if (position > 0 && command[position - 1] == '$')
                return true;
            if (position > 1 && command[position - 2] == '$' && command[position - 1] == '{')
                return true;
            ++position;
        }
        return false;
    };

    return references_name("XORG_PREFIX") || references_name("XORG_CONFIG");
}

/// @brief Detects whether any build step references an Xorg environment variable.
///
/// @param node Package node whose commands are scanned.
/// @return True when any step command references XORG_PREFIX or XORG_CONFIG.
/// @throws None.
bool node_references_xorg_environment(const core::PackageNode &node)
{
    for (const auto &step : node.steps)
    {
        for (const auto &command : step.commands)
        {
            if (command_references_xorg_environment(command))
                return true;
        }
    }
    return false;
}
} // namespace

using namespace alfs::core;

/// @brief Loads conditional optional-dependency configure rules.
/// @param toml_path Path to the optional flag rules file.
/// @return None.
/// @throws std::runtime_error If the file contains invalid TOML or settings.
void DependencyResolver::load_optional_flag_rules(const std::filesystem::path &toml_path)
{
    optional_flag_rules_ = core::OptionalFlagRules::load_from_file(toml_path);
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
    if (auto arr = tbl["break"].as_array())
    {
        for (const auto &item : *arr)
        {
            if (auto t = item.as_table())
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
                    if (auto flags = (*t)[key].as_array())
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

namespace
{
/// @brief Rejects configuration values the resolver cannot plan for.
///
/// @param config Profile and package-selection settings.
/// @throws std::runtime_error If a setting is invalid.
void validate_config(const DistroConfig &config)
{
    if (!is_supported_profile(config.profile))
    {
        throw std::runtime_error(
            "Unsupported build profile '" + config.profile +
            "'. Expected lfs, mlfs, glfs, blfs-lfs, blfs-mlfs, slfs-lfs, or slfs-mlfs.");
    }
    if (config.mta != "" && config.mta != "postfix" && config.mta != "sendmail" &&
        config.mta != "exim")
    {
        throw std::runtime_error("MTA must be empty, postfix, sendmail, or exim.");
    }
    if (std::any_of(config.selected_packages.begin(), config.selected_packages.end(),
                    [&](const std::string &package)
                    { return package.starts_with("glfs:") && config.profile != "glfs"; }))
    {
        throw std::runtime_error(
            "GLFS selections require the glfs profile, which uses the MLFS base.");
    }
    if (config.jobs < 1)
    {
        throw std::runtime_error("Build jobs must be a positive integer.");
    }
    if (config.name.empty() || config.target_arch.empty())
    {
        throw std::runtime_error("Distribution name and target architecture must not be empty.");
    }
    if (config.init_system != "systemd" && config.init_system != "sysv")
    {
        throw std::runtime_error("Init system must be either systemd or sysv.");
    }
    if (!config.paper_size.empty() && config.paper_size != "A4" && config.paper_size != "letter")
    {
        throw std::runtime_error("Paper size must be either A4 or letter.");
    }
}

/// @brief Appends @p value unless @p values already contains it.
/// @param values Ordered list without duplicates.
/// @param value Value to add.
/// @throws None.
void append_unique(std::vector<std::string> &values, const std::string &value)
{
    if (std::find(values.begin(), values.end(), value) == values.end())
    {
        values.push_back(value);
    }
}

/// @brief Splits a selection into its package and optional group member.
///
/// @param selection Selection such as `blfs:xorg7-lib` or `blfs:xorg7-lib/libX11`.
/// @return Package reference and member name (empty for a whole package).
/// @throws None.
std::pair<std::string, std::string> split_member_selection(const std::string &selection)
{
    const std::size_t book_separator = selection.find(':');
    const std::size_t member_separator = selection.find(
        kGroupMemberSeparator, book_separator == std::string::npos ? 0 : book_separator + 1);
    if (member_separator == std::string::npos)
    {
        return {selection, std::string{}};
    }
    return {selection.substr(0, member_separator), selection.substr(member_separator + 1)};
}

/// @brief Adds `mkdir -p /etc/sudoers.d` to steps that write a sudoers drop-in.
///
/// @details Without sudo in the plan nothing creates the directory that the
/// Xorg environment page writes its drop-in to.
///
/// @param node Package node to patch.
/// @throws None.
void ensure_sudoers_directory(PackageNode &node)
{
    for (auto &step : node.steps)
    {
        const bool writes_sudoers_dropin =
            std::any_of(step.commands.begin(), step.commands.end(), [](const std::string &command)
                        { return command.find("/etc/sudoers.d") != std::string::npos; });
        if (!writes_sudoers_dropin)
        {
            continue;
        }
        const bool already_creates_dir =
            std::any_of(step.commands.begin(), step.commands.end(), [](const std::string &command)
                        { return command.find("mkdir -p /etc/sudoers.d") != std::string::npos; });
        if (!already_creates_dir)
        {
            step.commands.insert(step.commands.begin(), "mkdir -p /etc/sudoers.d");
        }
    }
}

/// @brief Keeps only the chosen members of a grouped package.
///
/// @param group Grouped package node to trim.
/// @param chosen Member names to keep.
/// @throws None.
void keep_group_members(PackageNode &group, const std::set<std::string> &chosen)
{
    const std::vector<GroupMember> members = group_members(group);
    std::set<std::string> dropped_units;
    std::set<int> kept_artifacts;
    std::set<int> dropped_artifacts;
    for (const GroupMember &member : members)
    {
        const bool keep = chosen.count(member.name) != 0;
        if (!keep)
        {
            dropped_units.insert(member.unit_file);
        }
        if (member.artifact_index >= 0)
        {
            (keep ? kept_artifacts : dropped_artifacts).insert(member.artifact_index);
        }
    }
    std::erase_if(group.steps,
                  [&](const BuildStep &step)
                  {
                      if (!step.resume_unit.starts_with("package:"))
                      {
                          return false;
                      }
                      std::string file = step.resume_unit.substr(8);
                      if (const auto phase = file.find(":phase-"); phase != std::string::npos)
                      {
                          file.resize(phase);
                      }
                      return dropped_units.count(file) != 0;
                  });
    std::vector<SourceArtifact> remaining_artifacts;
    for (std::size_t index = 0; index < group.artifacts.size(); ++index)
    {
        const int artifact = static_cast<int>(index);
        if (!dropped_artifacts.count(artifact) || kept_artifacts.count(artifact))
        {
            remaining_artifacts.push_back(std::move(group.artifacts[index]));
        }
    }
    group.artifacts = std::move(remaining_artifacts);
    group.selected_subpackages.assign(chosen.begin(), chosen.end());
}

/// @brief Node identifier of the BLFS Xorg build environment page.
const std::string kXorgEnvId = "blfs:xorg-env";

/// @brief Node identifier of the BLFS "Bash Shell Startup Files" page.
const std::string kShellStartupId = "blfs:postlfs-config-profile";

/// @brief Adjacency sets keyed by node identifier.
using EdgeMap = std::unordered_map<std::string, std::unordered_set<std::string>>;
} // namespace

/// @brief One `resolve` call: indexes, scheduled set, dependency edges, and order.
///
/// @details The phases run in order: index the loaded nodes, fill missing
/// GLFS checksums, apply cycle breakers, schedule the base system, the
/// selections and their dependencies, build the hard/soft dependency edges,
/// sort topologically while relaxing soft cycles, move movable selections
/// to the end, trim partially selected groups, and keep only scheduled nodes.
class DependencyResolver::Resolution
{
public:
    /// @brief Prepares a resolution for validated settings.
    /// @param resolver Resolver holding the cycle-breaker rules.
    /// @param config Profile and package-selection settings.
    /// @throws None.
    Resolution(const DependencyResolver &resolver, const DistroConfig &config);

    /// @brief Runs every phase.
    /// @param all_nodes Package nodes loaded from the configured books.
    /// @return Plan with scheduled nodes in build order (optional-flag rules not yet applied).
    /// @throws std::runtime_error If a reference cannot be resolved or a hard cycle exists.
    BuildPlan run(const std::vector<PackageNode> &all_nodes);

private:
    void index_nodes(const std::vector<PackageNode> &all_nodes);
    void fill_glfs_checksums(const std::vector<PackageNode> &all_nodes);
    std::string resolve_id(const std::string &raw, const PackageNode *source = nullptr) const;
    std::string resolve_virtual_provider(const std::string &raw, const std::string &provider,
                                         const PackageNode *source) const;
    std::string choose_candidate(const std::string &raw, const std::vector<std::string> &candidates,
                                 const PackageNode *source) const;
    bool references_with_classes(const PackageNode &from, const std::string &target) const;
    bool cycle_path_active(const CycleBreakRule &rule) const;
    void warn_manual_placeholders();
    void apply_cycle_breakers();
    void apply_cycle_breaker(const CycleBreakRule &rule);
    void enqueue_dependencies(const PackageNode &node, std::queue<std::string> &queue);
    void schedule_base_system(const std::vector<PackageNode> &all_nodes);
    void schedule_selections();
    void drain_worklist();
    void schedule_full_passes();
    void schedule_xorg_environment();
    void schedule_shell_startup_files();
    void build_edges(const std::vector<PackageNode> &all_nodes);
    void add_reference_edges(const std::string &id, const PackageNode &node);
    void sort_topologically();
    bool path_exists(const std::string &start, const std::string &target) const;
    std::string relax_soft_cycle();
    [[noreturn]] void throw_hard_cycle();
    void move_selections_last();
    void trim_partial_groups();
    void keep_scheduled_nodes();

    const DependencyResolver &resolver_;
    const DistroConfig &config_;
    BookSource base_book_;
    BuildPlan plan_;

    /// @brief Section ids (and page names) to every node that defines them.
    std::unordered_map<std::string, std::vector<std::string>> xml_to_nodes_;
    /// @brief (book, section id or page name) to the preferred node.
    std::map<std::pair<BookSource, std::string>, std::string> book_xml_to_node_;
    /// @brief Reduced pass-1 nodes and the full node that must follow them.
    std::vector<std::pair<std::string, std::string>> active_cycle_splits_;

    std::unordered_set<std::string> needed_;
    std::queue<std::string> worklist_;
    std::unordered_set<std::string> selected_packages_;
    /// @brief Partial selections of grouped packages ("blfs:xorg7-lib/libX11").
    std::map<std::string, std::set<std::string>> member_selections_;
    std::unordered_set<std::string> fully_selected_;
    bool inject_xorg_env_dependency_ = false;
    bool shell_startup_first_ = false;
    /// @brief Edges that only order nodes: kept out of `resolved_dependencies`,
    ///        so they do not trigger cascade rebuilds.
    EdgeMap ordering_only_deps_;

    EdgeMap hard_deps_;
    EdgeMap soft_deps_;
    /// @brief Soft edges that come only from optional references; these are
    ///        the first ones dropped when a soft cycle has to be relaxed.
    EdgeMap optional_only_deps_;
    /// @brief dependency -> dependents, for the topological sort.
    EdgeMap adj_;
    std::unordered_map<std::string, int> in_degree_;
    std::unordered_set<std::string> emitted_;
};

DependencyResolver::Resolution::Resolution(const DependencyResolver &resolver,
                                           const DistroConfig &config)
    : resolver_(resolver)
    , config_(config)
    , base_book_(profile_uses_mlfs_base(config.profile) ? BookSource::MLFS : BookSource::LFS)
{
    plan_.distro_name = config.name;
    plan_.profile = config.profile;
    plan_.target_arch = config.target_arch;
    plan_.init_system = config.init_system;
}

BuildPlan DependencyResolver::Resolution::run(const std::vector<PackageNode> &all_nodes)
{
    index_nodes(all_nodes);
    // Book errors first: a dependency a package cannot build without becomes required.
    resolver_.optional_flag_rules_.require_dependencies(plan_.nodes);
    fill_glfs_checksums(all_nodes);
    // 1. Apply explicit 2-pass cycle breaker rules from cycle_breakers.toml.
    apply_cycle_breakers();
    // 2. Collect the transitive closure of needed packages.
    schedule_base_system(all_nodes);
    schedule_selections();
    drain_worklist();
    schedule_full_passes();
    schedule_xorg_environment();
    schedule_shell_startup_files();
    // 3. Build the dependency edges (dep -> dependent).
    build_edges(all_nodes);
    // 4. Kahn's topological sort with iterative soft-edge cycle relaxation.
    sort_topologically();
    move_selections_last();
    trim_partial_groups();
    keep_scheduled_nodes();
    warn_manual_placeholders();
    return std::move(plan_);
}

/// @brief Warns about scheduled packages whose book commands need the user's values.
///
/// @details The loader leaves out commands with placeholders such as
/// `<username>` that have no value; the user sets them in `[replaceables]`
/// of `distro.toml` (or in the configurator) and plans again, or runs the
/// commands by hand on the finished system.
///
/// @throws None.
void DependencyResolver::Resolution::warn_manual_placeholders()
{
    for (const std::string &id : plan_.execution_order)
    {
        const PackageNode &node = plan_.nodes.at(id);
        if (node.manual_placeholders.empty())
            continue;
        std::string names;
        for (const std::string &placeholder : node.manual_placeholders)
        {
            if (!names.empty())
                names += ", ";
            names += placeholder;
        }
        std::string warning = "Book commands of ";
        warning.append(id).append(" that need ").append(names);
        warning += " were left out; set them in [replaceables] of distro.toml and plan again, "
                   "or run them by hand after the build.";
        plan_.warnings.push_back(std::move(warning));
    }
}

/// @brief Collects every node and the lookup tables for unqualified references.
///
/// @details A buildable node wins over a non-buildable one with the same id.
/// External links (`ulink`) name rendered pages such as x7lib.html, whose
/// basename can differ from the section id (xorg7-lib); those page names
/// become aliases unless they collide with a real id.
///
/// @param all_nodes Package nodes loaded from the configured books.
/// @throws None.
void DependencyResolver::Resolution::index_nodes(const std::vector<PackageNode> &all_nodes)
{
    for (const auto &node : all_nodes)
    {
        auto existing_node = plan_.nodes.find(node.node_id);
        if (existing_node == plan_.nodes.end() ||
            (!existing_node->second.buildable && node.buildable))
        {
            plan_.nodes[node.node_id] = node;
        }
        append_unique(xml_to_nodes_[node.xml_id], node.node_id);
        const auto key = std::make_pair(node.book, node.xml_id);
        auto existing = book_xml_to_node_.find(key);
        if (existing == book_xml_to_node_.end() ||
            (!plan_.nodes.at(existing->second).buildable && node.buildable))
        {
            book_xml_to_node_[key] = node.node_id;
        }
    }
    for (const auto &node : all_nodes)
    {
        if (node.html_name.empty() || xml_to_nodes_.count(node.html_name))
        {
            continue;
        }
        const auto key = std::make_pair(node.book, node.html_name);
        if (!book_xml_to_node_.count(key))
        {
            book_xml_to_node_[key] = node.node_id;
        }
    }
    for (const auto &node : all_nodes)
    {
        if (node.html_name.empty())
        {
            continue;
        }
        auto &candidates = xml_to_nodes_[node.html_name];
        if (std::find(candidates.begin(), candidates.end(), node.node_id) == candidates.end() &&
            std::none_of(candidates.begin(), candidates.end(), [&](const std::string &candidate)
                         { return plan_.nodes.at(candidate).xml_id == node.html_name; }))
        {
            candidates.push_back(node.node_id);
        }
    }
}

/// @brief Copies BLFS checksums to GLFS artifacts that have none.
///
/// @details Only a filename with exactly one BLFS checksum is used.
///
/// @param all_nodes Package nodes loaded from the configured books.
/// @throws None.
void DependencyResolver::Resolution::fill_glfs_checksums(const std::vector<PackageNode> &all_nodes)
{
    std::unordered_map<std::string, std::set<std::pair<std::string, std::string>>>
        blfs_checksum_by_filename;
    for (const auto &node : all_nodes)
    {
        if (node.book != BookSource::BLFS)
        {
            continue;
        }
        for (const auto &artifact : node.artifacts)
        {
            if (artifact.filename.empty() || artifact.hash_algo.empty() ||
                artifact.checksum.empty())
            {
                continue;
            }
            blfs_checksum_by_filename[artifact.filename].insert(
                {artifact.hash_algo, artifact.checksum});
        }
    }
    for (auto &entry : plan_.nodes)
    {
        PackageNode &node = entry.second;
        if (node.book != BookSource::GLFS)
        {
            continue;
        }
        for (auto &artifact : node.artifacts)
        {
            if (!artifact.checksum.empty() || artifact.filename.empty())
            {
                continue;
            }
            const auto match = blfs_checksum_by_filename.find(artifact.filename);
            if (match == blfs_checksum_by_filename.end() || match->second.size() != 1)
            {
                continue;
            }
            const auto &[hash_algo, checksum] = *match->second.begin();
            artifact.hash_algo = hash_algo;
            artifact.checksum = checksum;
        }
    }
}

/// @brief Resolves a dependency reference to a node identifier.
///
/// @param raw Qualified id, unqualified section id, or page name.
/// @param source Node that contains the reference; its book is preferred.
/// @return Resolved node id, or an empty string when nothing matches.
/// @throws std::runtime_error If the reference is ambiguous.
std::string DependencyResolver::Resolution::resolve_id(const std::string &raw,
                                                       const PackageNode *source) const
{
    if (is_server_mail_reference(raw))
    {
        return config_.mta.empty() ? "" : resolve_virtual_provider(raw, config_.mta, source);
    }
    if (is_x_window_reference(raw))
    {
        return resolve_virtual_provider(raw, kXServerProvider, source);
    }
    if (plan_.nodes.find(raw) != plan_.nodes.end())
    {
        return raw;
    }
    if (raw.find(':') != std::string::npos)
    {
        return "";
    }
    if (source)
    {
        if (auto it = book_xml_to_node_.find({source->book, raw}); it != book_xml_to_node_.end())
        {
            return it->second;
        }
    }
    if (auto it = xml_to_nodes_.find(raw); it != xml_to_nodes_.end())
    {
        return choose_candidate(raw, it->second, source);
    }
    return "";
}

/// @brief Resolves a virtual section (server-mail, x-window-system) to its provider package.
///
/// @details Candidates are the provider in the reference's book, in the source
/// node's book, and in BLFS; a buildable one wins.
///
/// @param raw Virtual section reference.
/// @param provider Provider section id, such as the configured MTA or `xorg-server`.
/// @param source Node that contains the reference, if any.
/// @return Provider node id, or an empty string when none is found.
/// @throws None.
std::string DependencyResolver::Resolution::resolve_virtual_provider(
    const std::string &raw, const std::string &provider, const PackageNode *source) const
{
    std::vector<std::string> candidate_ids;
    const auto add_candidate = [&](std::string_view book_prefix)
    {
        if (!book_prefix.empty())
        {
            append_unique(candidate_ids, std::string(book_prefix) + ":" + provider);
        }
    };
    const std::size_t raw_separator = raw.find(':');
    if (raw_separator != std::string::npos)
    {
        add_candidate(std::string_view(raw).substr(0, raw_separator));
    }
    if (source)
    {
        const std::size_t source_separator = source->node_id.find(':');
        if (source_separator != std::string::npos)
        {
            add_candidate(std::string_view(source->node_id).substr(0, source_separator));
        }
    }
    add_candidate("blfs");

    std::string non_buildable_candidate;
    for (const std::string &candidate : candidate_ids)
    {
        const auto found = plan_.nodes.find(candidate);
        if (found == plan_.nodes.end())
        {
            continue;
        }
        if (found->second.buildable)
        {
            return candidate;
        }
        if (non_buildable_candidate.empty())
        {
            non_buildable_candidate = candidate;
        }
    }
    return non_buildable_candidate;
}

/// @brief Picks one of several nodes that share an unqualified section id.
///
/// @details Prefers the buildable active base book. Otherwise the inactive
/// LFS/MLFS base and (outside the glfs profile) GLFS are ignored, since they
/// can never be scheduled; then the preferred companion book (GLFS in the
/// glfs profile, else BLFS), then the only buildable candidate. Non-buildable
/// sections (chapter intros, dependency lists) are never scheduled, so any
/// of them yields the same warning.
///
/// @param raw Unqualified reference.
/// @param candidates Nodes defining that id.
/// @param source Node that contains the reference, if any.
/// @return Chosen node id.
/// @throws std::runtime_error If several buildable candidates remain.
std::string
DependencyResolver::Resolution::choose_candidate(const std::string &raw,
                                                 const std::vector<std::string> &candidates,
                                                 const PackageNode *source) const
{
    if (candidates.size() == 1)
    {
        return candidates.front();
    }
    const auto base_candidate = std::find_if(candidates.begin(), candidates.end(),
                                             [&](const std::string &candidate)
                                             {
                                                 const auto node = plan_.nodes.find(candidate);
                                                 return node != plan_.nodes.end() &&
                                                        node->second.book == base_book_ &&
                                                        node->second.buildable;
                                             });
    if (base_candidate != candidates.end())
    {
        return *base_candidate;
    }

    std::vector<std::string> usable;
    for (const auto &candidate : candidates)
    {
        const auto node = plan_.nodes.find(candidate);
        if (node == plan_.nodes.end())
        {
            continue;
        }
        const BookSource book = node->second.book;
        if ((book == BookSource::LFS || book == BookSource::MLFS) && book != base_book_)
        {
            continue;
        }
        if (book == BookSource::GLFS && config_.profile != "glfs")
        {
            continue;
        }
        usable.push_back(candidate);
    }
    if (usable.size() == 1)
    {
        return usable.front();
    }
    const BookSource preferred_companion =
        config_.profile == "glfs" ? BookSource::GLFS : BookSource::BLFS;
    std::vector<std::string> preferred;
    std::vector<std::string> buildable;
    for (const auto &candidate : usable)
    {
        const auto &node = plan_.nodes.at(candidate);
        if (node.book == preferred_companion && node.buildable)
        {
            preferred.push_back(candidate);
        }
        if (node.buildable)
        {
            buildable.push_back(candidate);
        }
    }
    if (preferred.size() == 1)
    {
        return preferred.front();
    }
    if (preferred.empty() && buildable.size() == 1)
    {
        return buildable.front();
    }
    if (buildable.empty() && !usable.empty())
    {
        const auto companion =
            std::find_if(usable.begin(), usable.end(), [&](const std::string &candidate)
                         { return plan_.nodes.at(candidate).book == preferred_companion; });
        return companion != usable.end() ? *companion : usable.front();
    }
    std::ostringstream message;
    message << "Ambiguous dependency reference '" << raw << "'";
    if (source)
    {
        message << " from " << source->node_id;
    }
    message << "; qualify the reference with its book. Candidates:";
    for (const auto &candidate : candidates)
    {
        message << " " << candidate;
    }
    throw std::runtime_error(message.str());
}

/// @brief Tells whether a node references a target through an enabled dependency class.
///
/// @param from Node whose build-time references are checked.
/// @param target Fully qualified node id.
/// @return True for a required reference, or a recommended/optional one when enabled.
/// @throws std::runtime_error If a reference is ambiguous.
bool DependencyResolver::Resolution::references_with_classes(const PackageNode &from,
                                                             const std::string &target) const
{
    const auto resolve_from = [&](const std::string &dependency)
    {
        return resolve_id(dependency, &from);
    };
    return references_node(from.dependencies.required, target, resolve_from) ||
           (config_.include_recommended &&
            references_node(from.dependencies.recommended, target, resolve_from)) ||
           (config_.include_optional &&
            references_node(from.dependencies.optional, target, resolve_from));
}

/// @brief Applies every cycle-breaker rule whose cycle is active.
/// @throws std::runtime_error If a reference is ambiguous.
void DependencyResolver::Resolution::apply_cycle_breakers()
{
    for (const auto &rule : resolver_.cycle_rules_)
    {
        if (plan_.nodes.find(rule.target) == plan_.nodes.end() ||
            plan_.nodes.find(rule.before) == plan_.nodes.end())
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
        (plan_.nodes.count(rule.pass1_id) &&
         references_node(original_target.dependencies.required, rule.pass1_id,
                         [&](const std::string &dependency)
                         { return resolve_id(dependency, &original_target); }));
    if (!cycle_active || !target_needs_before)
    {
        return;
    }

    PackageNode pass1 =
        plan_.nodes.count(rule.pass1_id) ? plan_.nodes[rule.pass1_id] : plan_.nodes[rule.before];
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

/// @brief Queues the scheduled dependencies of a node.
///
/// @details Unresolved required references fail (except a server-mail
/// reference without a configured MTA); other unresolved or non-buildable
/// references only add a warning. Post-install (runtime) dependencies are
/// scheduled with the same class rules but never add an ordering edge.
///
/// @param node Node whose references are followed.
/// @param queue Queue receiving the resolved, not yet needed node ids.
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::enqueue_dependencies(const PackageNode &node,
                                                          std::queue<std::string> &queue)
{
    const auto enqueue_list =
        [&](const std::vector<std::string> &list, const std::string &kind, bool required)
    {
        for (const auto &dep : list)
        {
            const std::string resolved = resolve_id(dep, &node);
            if (resolved.empty())
            {
                const std::string message =
                    "Unresolved " + kind + " reference '" + dep + "' from " + node.node_id;
                if (required && !(config_.mta.empty() && is_server_mail_reference(dep)))
                {
                    throw std::runtime_error(message);
                }
                plan_.warnings.push_back(message);
                continue;
            }
            if (!plan_.nodes.at(resolved).buildable)
            {
                plan_.warnings.push_back(
                    "Dependency reference '" + dep + "' from " + node.node_id +
                    " points to a non-buildable book section and was not scheduled.");
                continue;
            }
            if (needed_.find(resolved) == needed_.end())
            {
                queue.push(resolved);
            }
        }
    };

    enqueue_list(node.dependencies.required, "required dependency", true);
    if (config_.include_recommended)
    {
        enqueue_list(node.dependencies.recommended, "recommended dependency", false);
    }
    if (config_.include_optional)
    {
        enqueue_list(node.dependencies.optional, "optional dependency", false);
    }
    enqueue_list(node.dependencies.runtime_required, "required runtime dependency", false);
    if (config_.include_recommended)
    {
        enqueue_list(node.dependencies.runtime_recommended, "recommended runtime dependency",
                     false);
    }
    if (config_.include_optional)
    {
        enqueue_list(node.dependencies.runtime_optional, "optional runtime dependency", false);
    }
}

/// @brief Queues every auto-scheduled buildable node of the active base book.
/// @param all_nodes Package nodes loaded from the configured books.
/// @throws std::runtime_error If the base book has no build steps.
void DependencyResolver::Resolution::schedule_base_system(const std::vector<PackageNode> &all_nodes)
{
    bool found_base = false;
    for (const auto &node : all_nodes)
    {
        if (node.book == base_book_ && node.buildable && node.auto_schedule)
        {
            worklist_.push(node.node_id);
            found_base = true;
        }
    }
    if (!found_base)
    {
        throw std::runtime_error("No " +
                                 std::string(base_book_ == BookSource::LFS ? "LFS" : "MLFS") +
                                 " build steps were found; cannot create a base system plan.");
    }
}

/// @brief Validates and queues the selected packages and group members.
/// @throws std::runtime_error If a selection is unknown, not buildable,
///         from the inactive base book, or names no member of its group.
void DependencyResolver::Resolution::schedule_selections()
{
    for (const auto &raw_selection : config_.selected_packages)
    {
        const auto [selection, member_name] = split_member_selection(raw_selection);
        const std::string resolved = resolve_id(selection);
        if (resolved.empty())
        {
            throw std::runtime_error("Selected package '" + selection +
                                     "' was not found in the loaded books.");
        }
        const PackageNode &node = plan_.nodes.at(resolved);
        if (!node.buildable)
        {
            throw std::runtime_error("Selected section '" + selection +
                                     "' has no executable build steps.");
        }
        if ((node.book == BookSource::LFS || node.book == BookSource::MLFS) &&
            node.book != base_book_)
        {
            throw std::runtime_error("Selected package '" + selection +
                                     "' belongs to the inactive LFS/MLFS base; "
                                     "choose the matching profile instead.");
        }
        if (member_name.empty())
        {
            fully_selected_.insert(resolved);
        }
        else
        {
            const auto members = group_members(node);
            const auto matches = [&](const GroupMember &member)
            {
                return member.name == member_name || member.label == member_name;
            };
            if (std::none_of(members.begin(), members.end(), matches))
            {
                throw std::runtime_error("Selected package '" + raw_selection +
                                         "' names no member of " + resolved + ".");
            }
            for (const GroupMember &member : members)
            {
                if (matches(member))
                {
                    member_selections_[resolved].insert(member.name);
                }
            }
        }
        selected_packages_.insert(resolved);
        worklist_.push(resolved);
    }
}

/// @brief Marks queued nodes as needed and queues their dependencies, until none are left.
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::drain_worklist()
{
    while (!worklist_.empty())
    {
        const std::string current = worklist_.front();
        worklist_.pop();
        if (!needed_.insert(current).second)
        {
            continue;
        }
        enqueue_dependencies(plan_.nodes.at(current), worklist_);
    }
}

/// @brief Schedules the full package after every scheduled reduced pass-1 build.
///
/// @details A pass-1 node is a reduced bootstrap build, so the final system
/// must not silently keep the feature-reduced variant. Repeats until no
/// further pass-1 node pulls in its full counterpart.
///
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::schedule_full_passes()
{
    for (bool added = true; added;)
    {
        added = false;
        for (const auto &[pass1_id, full_id] : active_cycle_splits_)
        {
            if (needed_.count(pass1_id) && !needed_.count(full_id) &&
                plan_.nodes.at(full_id).buildable)
            {
                worklist_.push(full_id);
                added = true;
            }
        }
        drain_worklist();
    }
}

/// @brief Schedules the Xorg environment page when a needed node uses XORG_PREFIX/XORG_CONFIG.
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::schedule_xorg_environment()
{
    const auto xorg_node = plan_.nodes.find(kXorgEnvId);
    if (xorg_node == plan_.nodes.end() || !xorg_node->second.buildable)
    {
        return;
    }
    inject_xorg_env_dependency_ = std::any_of(
        needed_.begin(), needed_.end(),
        [&](const std::string &id)
        {
            if (id == kXorgEnvId)
            {
                return false;
            }
            const auto node = plan_.nodes.find(id);
            return node != plan_.nodes.end() && node_references_xorg_environment(node->second);
        });
    if (!inject_xorg_env_dependency_)
    {
        return;
    }

    if (needed_.insert(kXorgEnvId).second)
    {
        std::queue<std::string> xorg_worklist;
        enqueue_dependencies(plan_.nodes.at(kXorgEnvId), xorg_worklist);
        while (!xorg_worklist.empty())
        {
            const std::string current = xorg_worklist.front();
            xorg_worklist.pop();
            if (!needed_.insert(current).second)
            {
                continue;
            }
            const auto node = plan_.nodes.find(current);
            if (node != plan_.nodes.end())
            {
                enqueue_dependencies(node->second, xorg_worklist);
            }
        }
    }
    if (needed_.count("blfs:sudo") == 0)
    {
        ensure_sudoers_directory(plan_.nodes.at(kXorgEnvId));
    }
}

/// @brief Schedules the BLFS shell startup files before every package past the base system.
///
/// @details The page writes `/etc/profile` with the `pathprepend`/`pathappend`
/// helpers that BLFS `profile.d` scripts use, plus `/etc/bashrc`, the
/// `profile.d` basics, and `/etc/dircolors`. Nothing references it, so it is
/// added whenever a non-base package is needed and ordered right after the
/// base system.
/// @throws None.
void DependencyResolver::Resolution::schedule_shell_startup_files()
{
    const auto startup = plan_.nodes.find(kShellStartupId);
    if (startup == plan_.nodes.end() || !startup->second.buildable)
        return;
    shell_startup_first_ = std::ranges::any_of(
        needed_, [&](const std::string &id)
        { return id != kShellStartupId && plan_.nodes.at(id).book != base_book_; });
    if (shell_startup_first_)
        needed_.insert(kShellStartupId);
}

/// @brief Builds the hard and soft edges between needed nodes.
///
/// @details Base-book nodes are chained in book order, and every other node
/// depends on the last base node. When the shell startup files are scheduled,
/// every other non-base node is ordered after them (an ordering-only edge).
///
/// @param all_nodes Package nodes loaded from the configured books (book order).
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::build_edges(const std::vector<PackageNode> &all_nodes)
{
    for (const auto &id : needed_)
    {
        add_reference_edges(id, plan_.nodes.at(id));
    }

    std::string previous_base_node;
    for (const auto &node : all_nodes)
    {
        if (node.book != base_book_ || !node.buildable || !node.auto_schedule ||
            !needed_.count(node.node_id))
        {
            continue;
        }
        if (!previous_base_node.empty())
        {
            hard_deps_[node.node_id].insert(previous_base_node);
        }
        previous_base_node = node.node_id;
    }
    if (previous_base_node.empty())
    {
        return;
    }
    for (const auto &id : needed_)
    {
        if (plan_.nodes.at(id).book != base_book_)
        {
            hard_deps_[id].insert(previous_base_node);
            if (shell_startup_first_ && id != kShellStartupId &&
                hard_deps_[id].insert(kShellStartupId).second)
                ordering_only_deps_[id].insert(kShellStartupId);
        }
    }
}

/// @brief Adds the edges of one needed node: required as hard, recommended/optional as soft.
///
/// @param id Needed node id.
/// @param node Needed node.
/// @throws std::runtime_error If a required reference cannot be resolved.
void DependencyResolver::Resolution::add_reference_edges(const std::string &id,
                                                         const PackageNode &node)
{
    if (inject_xorg_env_dependency_ && id != kXorgEnvId && node_references_xorg_environment(node))
    {
        hard_deps_[id].insert(kXorgEnvId);
    }
    for (const auto &raw : node.dependencies.required)
    {
        const std::string dep = resolve_id(raw, &node);
        if (dep.empty())
        {
            if (config_.mta.empty() && is_server_mail_reference(raw))
            {
                continue;
            }
            throw std::runtime_error("Unresolved dependency '" + raw + "' from " + node.node_id);
        }
        if (plan_.nodes.at(dep).buildable && needed_.count(dep) && dep != id)
        {
            hard_deps_[id].insert(dep);
        }
    }
    const auto soft_edge_target = [&](const std::string &raw) -> std::string
    {
        const std::string dep = resolve_id(raw, &node);
        if (dep.empty() || !plan_.nodes.at(dep).buildable || !needed_.count(dep) || dep == id ||
            hard_deps_[id].count(dep))
        {
            return "";
        }
        return dep;
    };
    if (config_.include_recommended)
    {
        for (const auto &raw : node.dependencies.recommended)
        {
            if (const std::string dep = soft_edge_target(raw); !dep.empty())
            {
                soft_deps_[id].insert(dep);
            }
        }
    }
    if (config_.include_optional)
    {
        for (const auto &raw : node.dependencies.optional)
        {
            if (const std::string dep = soft_edge_target(raw);
                !dep.empty() && soft_deps_[id].insert(dep).second)
            {
                optional_only_deps_[id].insert(dep);
            }
        }
    }
}

/// @brief Orders the needed nodes with Kahn's algorithm, relaxing soft cycles.
///
/// @details Among ready nodes, selected packages come last and otherwise
/// the order is alphabetical, so the result is deterministic.
///
/// @throws std::runtime_error If a cycle of hard edges remains.
void DependencyResolver::Resolution::sort_topologically()
{
    for (const auto &id : needed_)
    {
        in_degree_[id] = 0;
    }
    for (const auto &id : needed_)
    {
        for (const auto &dep : hard_deps_[id])
        {
            if (adj_[dep].insert(id).second)
            {
                in_degree_[id]++;
            }
        }
        for (const auto &dep : soft_deps_[id])
        {
            if (adj_[dep].insert(id).second)
            {
                in_degree_[id]++;
            }
        }
    }

    const auto compare_ready = [&](const std::string &left, const std::string &right)
    {
        const bool left_selected = selected_packages_.count(left) != 0;
        const bool right_selected = selected_packages_.count(right) != 0;
        if (left_selected != right_selected)
        {
            return left_selected;
        }
        return left > right;
    };
    std::priority_queue<std::string, std::vector<std::string>, decltype(compare_ready)> ready(
        compare_ready);
    for (const auto &[id, degree] : in_degree_)
    {
        if (degree == 0)
        {
            ready.push(id);
        }
    }

    while (emitted_.size() < needed_.size())
    {
        while (!ready.empty())
        {
            const std::string node = ready.top();
            ready.pop();
            if (!emitted_.insert(node).second)
            {
                continue;
            }
            plan_.execution_order.push_back(node);
            for (const auto &dependent : adj_[node])
            {
                if (--in_degree_[dependent] == 0)
                {
                    ready.push(dependent);
                }
            }
        }
        if (emitted_.size() == needed_.size())
        {
            break;
        }
        // The queue stalled at a dependency cycle; remove one cyclic soft edge.
        const std::string released = relax_soft_cycle();
        if (released.empty())
        {
            // Only true hard-only cycles remain.
            break;
        }
        if (in_degree_[released] == 0)
        {
            ready.push(released);
        }
    }
    if (plan_.execution_order.size() != needed_.size())
    {
        throw_hard_cycle();
    }
}

/// @brief Tells whether @p target is reachable from @p start through unemitted nodes.
/// @param start Node to start from.
/// @param target Node to reach.
/// @return True when a path along `adj_` exists.
/// @throws None.
bool DependencyResolver::Resolution::path_exists(const std::string &start,
                                                 const std::string &target) const
{
    std::vector<std::string> pending{start};
    std::unordered_set<std::string> visited;
    while (!pending.empty())
    {
        std::string current = std::move(pending.back());
        pending.pop_back();
        if (current == target)
        {
            return true;
        }
        if (!visited.insert(current).second)
        {
            continue;
        }
        const auto dependents = adj_.find(current);
        if (dependents == adj_.end())
        {
            continue;
        }
        for (const auto &next : dependents->second)
        {
            if (!emitted_.count(next))
            {
                pending.push_back(next);
            }
        }
    }
    return false;
}

/// @brief Drops one soft edge that lies on a cycle and records a warning.
///
/// @details Optional edges are relaxed before recommended ones so the
/// stronger "recommended" ordering survives whenever possible. Candidates are
/// tried in alphabetical order.
///
/// @return Node that lost an incoming edge, or an empty string when no soft
///         edge lies on a cycle.
/// @throws None.
std::string DependencyResolver::Resolution::relax_soft_cycle()
{
    std::vector<std::string> remaining;
    for (const auto &id : needed_)
    {
        if (!emitted_.count(id))
        {
            remaining.push_back(id);
        }
    }
    std::sort(remaining.begin(), remaining.end());

    std::string candidate;
    std::string dependency_to_drop;
    for (const bool optional_pass : {true, false})
    {
        for (const auto &id : remaining)
        {
            std::vector<std::string> soft_dependencies;
            for (const auto &dependency : soft_deps_[id])
            {
                const bool optional_edge = optional_only_deps_[id].count(dependency) != 0;
                if (optional_edge == optional_pass)
                {
                    soft_dependencies.push_back(dependency);
                }
            }
            std::sort(soft_dependencies.begin(), soft_dependencies.end());
            for (const auto &dependency : soft_dependencies)
            {
                if (!emitted_.count(dependency) && path_exists(id, dependency))
                {
                    candidate = id;
                    dependency_to_drop = dependency;
                    break;
                }
            }
            if (!candidate.empty())
            {
                break;
            }
        }
        if (!candidate.empty())
        {
            break;
        }
    }
    if (candidate.empty())
    {
        return candidate;
    }
    plan_.warnings.push_back(
        "Dependency cycle relaxed: " + candidate + " is built before its " +
        (optional_only_deps_[candidate].count(dependency_to_drop) ? "optional" : "recommended") +
        " dependency " + dependency_to_drop + ".");
    soft_deps_[candidate].erase(dependency_to_drop);
    optional_only_deps_[candidate].erase(dependency_to_drop);
    adj_[dependency_to_drop].erase(candidate);
    in_degree_[candidate]--;
    return candidate;
}

/// @brief Reports a cycle of hard edges among the nodes that could not be ordered.
///
/// @details Locates one concrete hard cycle among the blocked nodes so the
/// message names the packages that need a cycle_breakers.toml rule instead
/// of listing every node that is merely waiting behind it.
///
/// @throws std::runtime_error Always.
void DependencyResolver::Resolution::throw_hard_cycle()
{
    std::vector<std::string> blocked;
    for (const auto &id : needed_)
    {
        if (!emitted_.count(id))
        {
            blocked.push_back(id);
        }
    }
    std::sort(blocked.begin(), blocked.end());
    const auto sorted_hard_dependencies = [&](const std::string &id)
    {
        std::vector<std::string> dependencies(hard_deps_[id].begin(), hard_deps_[id].end());
        std::sort(dependencies.begin(), dependencies.end());
        return dependencies;
    };

    std::vector<std::string> cycle;
    {
        std::unordered_map<std::string, int> state;
        std::vector<std::string> stack;
        std::function<bool(const std::string &)> visit = [&](const std::string &id) -> bool
        {
            state[id] = 1;
            stack.push_back(id);
            for (const auto &dependency : sorted_hard_dependencies(id))
            {
                if (emitted_.count(dependency))
                {
                    continue;
                }
                if (state[dependency] == 1)
                {
                    const auto first = std::find(stack.begin(), stack.end(), dependency);
                    cycle.assign(first, stack.end());
                    cycle.push_back(dependency);
                    return true;
                }
                if (state[dependency] == 0 && visit(dependency))
                {
                    return true;
                }
            }
            stack.pop_back();
            state[id] = 2;
            return false;
        };
        for (const auto &id : blocked)
        {
            if (state[id] == 0 && visit(id))
            {
                break;
            }
        }
    }

    std::ostringstream oss;
    oss << "Hard dependency cycle detected!";
    if (!cycle.empty())
    {
        oss << "\n  Cycle (package -> required dependency): ";
        for (std::size_t index = 0; index < cycle.size(); ++index)
        {
            oss << (index == 0 ? "" : " -> ") << cycle[index];
        }
        oss << "\n  Add a [[break]] rule to rules/cycle_breakers.toml that builds "
               "one of these packages in a reduced pass 1 first.";
    }
    oss << "\nBlocked nodes:\n";
    for (const auto &id : blocked)
    {
        oss << "  - " << id << " <- ";
        for (const auto &dep : sorted_hard_dependencies(id))
        {
            if (!emitted_.count(dep))
            {
                oss << dep << " ";
            }
        }
        oss << "\n";
    }
    throw std::runtime_error(oss.str());
}

/// @brief Moves selections that nothing unselected depends on to the end of the order.
///
/// @details Every edge that survived cycle relaxation constrains the final
/// order, so soft dependents are considered as well: moving a selection
/// behind an unselected package that recommends it would build that package
/// without its recommended dependency.
///
/// @throws None.
void DependencyResolver::Resolution::move_selections_last()
{
    EdgeMap dependents;
    for (const EdgeMap *edges : {&hard_deps_, &soft_deps_})
    {
        for (const auto &[dependent, dependencies] : *edges)
        {
            for (const auto &dependency : dependencies)
            {
                dependents[dependency].insert(dependent);
            }
        }
    }
    std::unordered_set<std::string> movable_selections;
    for (const auto &selected : selected_packages_)
    {
        std::vector<std::string> pending{selected};
        std::unordered_set<std::string> visited{selected};
        bool has_unselected_dependent = false;
        while (!pending.empty() && !has_unselected_dependent)
        {
            const std::string current = std::move(pending.back());
            pending.pop_back();
            for (const auto &dependent : dependents[current])
            {
                if (!visited.insert(dependent).second)
                {
                    continue;
                }
                if (!selected_packages_.count(dependent))
                {
                    has_unselected_dependent = true;
                    break;
                }
                pending.push_back(dependent);
            }
        }
        if (!has_unselected_dependent)
        {
            movable_selections.insert(selected);
        }
    }
    if (movable_selections.empty())
    {
        return;
    }
    std::vector<std::string> reordered;
    std::vector<std::string> selected_at_end;
    for (const auto &id : plan_.execution_order)
    {
        (movable_selections.count(id) ? selected_at_end : reordered).push_back(id);
    }
    reordered.insert(reordered.end(), selected_at_end.begin(), selected_at_end.end());
    plan_.execution_order = std::move(reordered);
}

/// @brief Builds only the chosen members of partially selected groups.
///
/// @details A group is built completely when it is also selected as a whole
/// or another scheduled package depends on it.
///
/// @throws None.
void DependencyResolver::Resolution::trim_partial_groups()
{
    for (const auto &[group_id, chosen] : member_selections_)
    {
        if (fully_selected_.count(group_id))
        {
            continue;
        }
        const bool needed_in_full =
            std::any_of(needed_.begin(), needed_.end(),
                        [&](const std::string &id)
                        {
                            return id != group_id && (hard_deps_[id].count(group_id) ||
                                                      soft_deps_[id].count(group_id));
                        });
        if (needed_in_full)
        {
            plan_.warnings.push_back(group_id +
                                     " is built completely because other packages depend on it.");
            continue;
        }
        keep_group_members(plan_.nodes.at(group_id), chosen);
    }
}

/// @brief Records resolved dependencies and drops every node that is not scheduled.
/// @throws std::runtime_error If a runtime reference is ambiguous.
void DependencyResolver::Resolution::keep_scheduled_nodes()
{
    std::map<std::string, PackageNode> filtered_nodes;
    for (const auto &id : plan_.execution_order)
    {
        PackageNode &planned = plan_.nodes.at(id);
        std::set<std::string> resolved_dependencies(hard_deps_[id].begin(), hard_deps_[id].end());
        resolved_dependencies.insert(soft_deps_[id].begin(), soft_deps_[id].end());
        for (const std::string &ordering_only : ordering_only_deps_[id])
            resolved_dependencies.erase(ordering_only);
        planned.resolved_dependencies.assign(resolved_dependencies.begin(),
                                             resolved_dependencies.end());

        std::set<std::string> runtime_dependencies;
        const auto add_runtime = [&](const std::vector<std::string> &references)
        {
            for (const auto &reference : references)
            {
                const std::string resolved = resolve_id(reference, &planned);
                if (!resolved.empty() && resolved != id && needed_.count(resolved))
                {
                    runtime_dependencies.insert(resolved);
                }
            }
        };
        add_runtime(planned.dependencies.runtime_required);
        if (config_.include_recommended)
        {
            add_runtime(planned.dependencies.runtime_recommended);
        }
        if (config_.include_optional)
        {
            add_runtime(planned.dependencies.runtime_optional);
        }
        planned.resolved_runtime_dependencies.assign(runtime_dependencies.begin(),
                                                     runtime_dependencies.end());
        filtered_nodes[id] = std::move(plan_.nodes[id]);
    }
    plan_.nodes = std::move(filtered_nodes);
}

/// @brief Resolves selected dependencies and produces a deterministic build plan.
///
/// @param all_nodes Package nodes loaded from the configured books.
/// @param config Profile, dependency, and package-selection settings.
/// @return A build plan containing scheduled nodes and resolved direct dependencies.
/// @throws std::runtime_error If the profile is invalid or a dependency cannot be resolved.
BuildPlan DependencyResolver::resolve(const std::vector<PackageNode> &all_nodes,
                                      const DistroConfig &config) const
{
    validate_config(config);
    BuildPlan plan = Resolution(*this, config).run(all_nodes);
    optional_flag_rules_.apply(plan);
    return plan;
}
} // namespace alfs::parser