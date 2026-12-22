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

#include "DependencyResolverDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;
using namespace detail;

namespace detail
{
bool is_server_mail_reference(std::string_view reference)
{
    return reference == "server-mail" || reference == "blfs:server-mail" ||
           reference == "glfs:server-mail" || reference == "slfs:server-mail";
}
} // namespace detail

namespace
{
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
} // namespace

namespace detail
{
bool references_node(const std::vector<std::string> &dependencies, const std::string &target,
                     const std::function<std::string(const std::string &)> &resolve)
{
    return std::ranges::any_of(dependencies, [&](const std::string &dependency)
                               { return dependency == target || resolve(dependency) == target; });
}
} // namespace detail

namespace
{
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
} // namespace

namespace detail
{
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
} // namespace detail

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
    if (!config.mta.empty() && config.mta != "postfix" && config.mta != "sendmail" &&
        config.mta != "exim")
    {
        throw std::runtime_error("MTA must be empty, postfix, sendmail, or exim.");
    }
    if (std::ranges::any_of(config.selected_packages, [&](const std::string &package)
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
    if (const std::string problem = target_arch_problem(config.profile, config.target_arch);
        !problem.empty())
    {
        throw std::runtime_error(problem);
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
    if (std::ranges::find(values, value) == values.end())
    {
        values.push_back(value);
    }
}
} // namespace

namespace detail
{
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

void ensure_sudoers_directory(PackageNode &node)
{
    for (auto &step : node.steps)
    {
        const bool writes_sudoers_dropin =
            std::ranges::any_of(step.commands, [](const std::string &command)
                                { return command.find("/etc/sudoers.d") != std::string::npos; });
        if (!writes_sudoers_dropin)
        {
            continue;
        }
        const bool already_creates_dir = std::ranges::any_of(
            step.commands, [](const std::string &command)
            { return command.find("mkdir -p /etc/sudoers.d") != std::string::npos; });
        if (!already_creates_dir)
        {
            step.commands.insert(step.commands.begin(), "mkdir -p /etc/sudoers.d");
        }
    }
}

void keep_group_members(PackageNode &group, const std::set<std::string> &chosen)
{
    const std::vector<GroupMember> members = group_members(group);
    std::set<std::string> dropped_units;
    std::set<int> kept_artifacts;
    std::set<int> dropped_artifacts;
    for (const GroupMember &member : members)
    {
        const bool keep = chosen.contains(member.name);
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
                      return dropped_units.contains(file);
                  });
    std::vector<SourceArtifact> remaining_artifacts;
    for (std::size_t index = 0; index < group.artifacts.size(); ++index)
    {
        const int artifact = static_cast<int>(index);
        if (!dropped_artifacts.contains(artifact) || kept_artifacts.contains(artifact))
        {
            remaining_artifacts.push_back(std::move(group.artifacts[index]));
        }
    }
    group.artifacts = std::move(remaining_artifacts);
    group.selected_subpackages.assign(chosen.begin(), chosen.end());
}
} // namespace detail

DependencyResolver::Resolution::Resolution(const DependencyResolver &resolver,
                                           const DistroConfig &config, const ArchTarget &target)
    : resolver_(resolver)
    , config_(config)
    , target_(target)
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
        if (node.html_name.empty() || xml_to_nodes_.contains(node.html_name))
        {
            continue;
        }
        const auto key = std::make_pair(node.book, node.html_name);
        if (!book_xml_to_node_.contains(key))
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
        if (std::ranges::find(candidates, node.node_id) == candidates.end() &&
            std::ranges::none_of(candidates, [&](const std::string &candidate)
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
    if (plan_.nodes.contains(raw))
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
    const auto base_candidate =
        std::ranges::find_if(candidates,
                             [&](const std::string &candidate)
                             {
                                 const auto node = plan_.nodes.find(candidate);
                                 return node != plan_.nodes.end() &&
                                        node->second.book == base_book_ && node->second.buildable;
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
            std::ranges::find_if(usable, [&](const std::string &candidate)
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

/// @brief Resolves selected dependencies and produces a deterministic build plan.
///
/// @param all_nodes Package nodes loaded from the configured books.
/// @param config Profile, dependency, and package-selection settings.
/// @return A build plan containing scheduled nodes and resolved direct dependencies.
/// @throws std::runtime_error If the profile is invalid or a dependency cannot be resolved.
void DependencyResolver::set_arch_target(ArchTarget target)
{
    arch_target_ = std::move(target);
}

BuildPlan DependencyResolver::resolve(const std::vector<PackageNode> &all_nodes,
                                      const DistroConfig &config) const
{
    validate_config(config);
    const ArchTarget target =
        arch_target_ ? *arch_target_ : make_arch_target(config.target_arch, nullptr);
    if (target.arch != config.target_arch || target.cpu != config.target_cpu)
    {
        throw std::invalid_argument("The arch target (" + target.arch + ", CPU '" + target.cpu +
                                    "') does not match target_arch " + config.target_arch +
                                    " and target_cpu '" + config.target_cpu + "'.");
    }
    BuildPlan plan = Resolution(*this, config, target).run(all_nodes);
    optional_flag_rules_.apply(plan);
    arch_rules_.apply(plan, target);
    return plan;
}
} // namespace alfs::parser
