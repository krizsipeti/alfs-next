#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <format>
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
                    std::format("Unresolved {} reference '{}' from {}", kind, dep, node.node_id);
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
            if (skips_unsupported(node, resolved, kind, required))
                continue;
            if (!needed_.contains(resolved))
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

/// @brief Leaves out a dependency that cannot be built for the target architecture or
///        processor.
///
/// @param node Node whose reference is followed.
/// @param resolved Node ID of the dependency.
/// @param kind Dependency class for the messages, such as `recommended dependency`.
/// @param required Whether @p node cannot be built without the dependency.
/// @return True when the dependency is left out, with a warning; false when it can be
///         built for the target.
/// @throws std::runtime_error If a required dependency cannot be built for the target, or
///         a required reference on its way is ambiguous.
bool DependencyResolver::Resolution::skips_unsupported(const PackageNode &node,
                                                       const std::string &resolved,
                                                       const std::string &kind, bool required)
{
    const std::string unsupported = unsupported_reason(resolved);
    if (unsupported.empty())
        return false;
    if (required)
    {
        throw std::runtime_error(
            std::format("{} needs {} ({}), which {}.", node.node_id, resolved, kind, unsupported));
    }
    plan_.warnings.push_back(std::format("Not scheduling {} {} of {}: it {}.", kind, resolved,
                                         node.node_id, unsupported));
    return true;
}

/// @brief Tells why a package cannot be built for the target architecture or processor.
///
/// @details A package cannot be built when an `[[only]]` arch rule leaves the target
/// out (its architecture, or the features of a cross target's processor), or when one
/// of its required dependencies cannot be built. The answers are kept. A package on a
/// cycle of required dependencies counts as buildable while it is being worked out; an
/// answer that relied on that is not kept, so a later question sees the finished
/// answers. Nothing is checked when no `[[only]]` rule leaves the target out
/// (core::ArchRules::restricts()).
///
/// @param id Node ID of a loaded package.
/// @return Empty when the package can be built, otherwise a sentence part without its
///         subject, such as `needs blfs:java-bin, which builds only for x86_64, ...` or
///         `needs blfs:rust, which builds only for processors with sse2, ...`.
/// @throws std::runtime_error If a required reference of a package is ambiguous.
std::string DependencyResolver::Resolution::unsupported_reason(const std::string &id)
{
    if (!resolver_.arch_rules_.restricts(target_))
        return {};
    if (const auto known = unsupported_.find(id); known != unsupported_.end())
        return known->second;
    if (!checking_.insert(id).second)
    {
        ++provisional_answers_;
        return {};
    }
    const std::size_t provisional_before = provisional_answers_;
    std::string reason = resolver_.arch_rules_.unsupported_reason(id, target_);
    const PackageNode &node = plan_.nodes.at(id);
    for (auto dep = node.dependencies.required.begin();
         reason.empty() && dep != node.dependencies.required.end(); ++dep)
    {
        const std::string resolved = resolve_id(*dep, &node);
        if (resolved.empty() || !plan_.nodes.at(resolved).buildable)
            continue;
        if (const std::string inner = unsupported_reason(resolved); !inner.empty())
            reason = std::format("needs {}, which {}", resolved, inner);
    }
    checking_.erase(id);
    if (!reason.empty() || provisional_answers_ == provisional_before)
        unsupported_.emplace(id, reason);
    return reason;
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
        if (const std::string unsupported = unsupported_reason(resolved); !unsupported.empty())
        {
            throw std::runtime_error(
                std::format("Selected package '{}' {}.", selection, unsupported));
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
            if (std::ranges::none_of(members, matches))
            {
                throw std::runtime_error(std::format("Selected package '{}' names no member of {}.",
                                                     raw_selection, resolved));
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
            if (needed_.contains(pass1_id) && !needed_.contains(full_id) &&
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
    inject_xorg_env_dependency_ = std::ranges::any_of(
        needed_,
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
    ensure_sudoers_directory(plan_.nodes.at(kXorgEnvId));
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
                if (!selected_packages_.contains(dependent))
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
        (movable_selections.contains(id) ? selected_at_end : reordered).push_back(id);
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
        if (fully_selected_.contains(group_id))
        {
            continue;
        }
        const bool needed_in_full =
            std::ranges::any_of(needed_,
                                [&](const std::string &id)
                                {
                                    return id != group_id && (hard_deps_[id].contains(group_id) ||
                                                              soft_deps_[id].contains(group_id));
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
                if (!resolved.empty() && resolved != id && needed_.contains(resolved))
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

} // namespace alfs::parser
