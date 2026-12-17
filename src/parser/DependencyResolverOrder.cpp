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

} // namespace alfs::parser
