#include "alfs/parser/DependencyResolver.hpp"
#include <toml++/toml.hpp>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <map>
#include <algorithm>
#include <sstream>
#include <functional>
#include <limits>

namespace alfs::parser
{
    using namespace alfs::core;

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

                    if (auto flags = (*t)["extra_configure_flags"].as_array())
                    {
                        for (const auto &f : *flags)
                        {
                            if (auto s = f.value<std::string>())
                            {
                                rule.extra_configure_flags.push_back(*s);
                            }
                        }
                    }

                    if (!rule.target.empty() && !rule.before.empty() && !rule.pass1_id.empty())
                    {
                        cycle_rules_.push_back(std::move(rule));
                    }
                }
            }
        }
    }

    BuildPlan DependencyResolver::resolve(
        const std::vector<PackageNode> &all_nodes,
        const DistroConfig &config) const
    {
        BuildPlan plan;
        plan.target_arch = config.target_arch;

        std::unordered_map<std::string, std::string> xml_to_node;
        for (const auto &node : all_nodes)
        {
            plan.nodes[node.node_id] = node;
            if (xml_to_node.find(node.xml_id) == xml_to_node.end())
            {
                xml_to_node[node.xml_id] = node.node_id;
            }
        }

        auto resolve_id = [&](const std::string &raw) -> std::string
        {
            if (plan.nodes.find(raw) != plan.nodes.end())
                return raw;
            if (auto it = xml_to_node.find(raw); it != xml_to_node.end())
                return it->second;
            return "";
        };

        // 1. Apply explicit 2-pass cycle breaker rules from cycle_breakers.toml
        for (const auto &rule : cycle_rules_)
        {
            if (plan.nodes.find(rule.target) != plan.nodes.end() &&
                plan.nodes.find(rule.before) != plan.nodes.end())
            {
                PackageNode pass1 = plan.nodes.count(rule.pass1_id)
                                        ? plan.nodes[rule.pass1_id]
                                        : plan.nodes[rule.before];
                pass1.node_id = rule.pass1_id;
                pass1.pass = 1;

                auto matches_target = [&](const std::string &dep)
                {
                    return dep == rule.target || resolve_id(dep) == rule.target;
                };

                pass1.dependencies.required.erase(
                    std::remove_if(pass1.dependencies.required.begin(), pass1.dependencies.required.end(), matches_target),
                    pass1.dependencies.required.end());
                pass1.dependencies.recommended.clear();
                pass1.dependencies.optional.clear();

                plan.nodes[pass1.node_id] = std::move(pass1);

                auto rewrite_to_pass1 = [&](std::vector<std::string> &deps)
                {
                    for (auto &dep : deps)
                    {
                        if (dep == rule.before || resolve_id(dep) == rule.before)
                        {
                            dep = rule.pass1_id;
                        }
                    }
                };

                auto &target_node = plan.nodes[rule.target];
                rewrite_to_pass1(target_node.dependencies.required);
                rewrite_to_pass1(target_node.dependencies.recommended);
                rewrite_to_pass1(target_node.dependencies.optional);
            }
        }

        // 2. Collect transitive closure of needed packages
        std::unordered_set<std::string> needed;
        std::queue<std::string> worklist;

        for (const auto &sel : config.selected_packages)
        {
            std::string resolved = resolve_id(sel);
            if (!resolved.empty())
            {
                worklist.push(resolved);
            }
        }

        while (!worklist.empty())
        {
            std::string curr = worklist.front();
            worklist.pop();
            if (!needed.insert(curr).second)
                continue;

            const auto &node = plan.nodes.at(curr);
            auto enqueue_list = [&](const std::vector<std::string> &list)
            {
                for (const auto &dep : list)
                {
                    std::string resolved = resolve_id(dep);
                    if (!resolved.empty() && needed.find(resolved) == needed.end())
                    {
                        worklist.push(resolved);
                    }
                }
            };

            enqueue_list(node.dependencies.required);
            if (config.include_recommended)
                enqueue_list(node.dependencies.recommended);
            if (config.include_optional)
                enqueue_list(node.dependencies.optional);
        }

        // 3. Build adjacency graph (dep -> dependent)
        std::unordered_map<std::string, std::unordered_set<std::string>> adj;
        std::unordered_map<std::string, std::unordered_set<std::string>> hard_deps;
        std::unordered_map<std::string, std::unordered_set<std::string>> soft_deps;

        for (const auto &id : needed)
        {
            const auto &node = plan.nodes.at(id);
            for (const auto &raw : node.dependencies.required)
            {
                std::string dep = resolve_id(raw);
                if (!dep.empty() && needed.count(dep) && dep != id)
                {
                    hard_deps[id].insert(dep);
                }
            }
            if (config.include_recommended)
            {
                for (const auto &raw : node.dependencies.recommended)
                {
                    std::string dep = resolve_id(raw);
                    if (!dep.empty() && needed.count(dep) && dep != id && !hard_deps[id].count(dep))
                    {
                        soft_deps[id].insert(dep);
                    }
                }
            }
            if (config.include_optional)
            {
                for (const auto &raw : node.dependencies.optional)
                {
                    std::string dep = resolve_id(raw);
                    if (!dep.empty() && needed.count(dep) && dep != id && !hard_deps[id].count(dep))
                    {
                        soft_deps[id].insert(dep);
                    }
                }
            }
        }

        // 4. Kahn's topological sort with iterative soft-edge cycle relaxation
        std::unordered_map<std::string, int> in_degree;
        for (const auto &id : needed)
            in_degree[id] = 0;

        for (const auto &id : needed)
        {
            for (const auto &dep : hard_deps[id])
            {
                if (adj[dep].insert(id).second)
                    in_degree[id]++;
            }
            for (const auto &dep : soft_deps[id])
            {
                if (adj[dep].insert(id).second)
                    in_degree[id]++;
            }
        }

        std::priority_queue<std::string, std::vector<std::string>, std::greater<std::string>> ready;
        for (const auto &[id, deg] : in_degree)
        {
            if (deg == 0)
                ready.push(id);
        }

        std::unordered_set<std::string> emitted;
        while (emitted.size() < needed.size())
        {
            while (!ready.empty())
            {
                std::string u = ready.top();
                ready.pop();
                if (!emitted.insert(u).second)
                    continue;

                plan.execution_order.push_back(u);

                for (const auto &v : adj[u])
                {
                    if (--in_degree[v] == 0)
                    {
                        ready.push(v);
                    }
                }
            }

            if (emitted.size() == needed.size())
                break;

            // Queue stalled due to a cycle: find a stuck node with 0 unbuilt hard deps
            // (or minimal unbuilt soft deps) and drop its unbuilt soft edges to break the loop.
            std::string candidate;
            size_t best_hard = std::numeric_limits<size_t>::max();
            size_t best_soft = std::numeric_limits<size_t>::max();

            std::vector<std::string> remaining;
            for (const auto &id : needed)
            {
                if (!emitted.count(id))
                    remaining.push_back(id);
            }
            std::sort(remaining.begin(), remaining.end());

            for (const auto &id : remaining)
            {
                size_t unbuilt_hard = 0;
                for (const auto &d : hard_deps[id])
                {
                    if (!emitted.count(d))
                        unbuilt_hard++;
                }
                size_t unbuilt_soft = 0;
                for (const auto &d : soft_deps[id])
                {
                    if (!emitted.count(d))
                        unbuilt_soft++;
                }

                if (unbuilt_soft > 0 &&
                    (unbuilt_hard < best_hard || (unbuilt_hard == best_hard && unbuilt_soft < best_soft)))
                {
                    best_hard = unbuilt_hard;
                    best_soft = unbuilt_soft;
                    candidate = id;
                }
            }
            if (candidate.empty())
            {
                // Only true hard-only cycles remain
                break;
            }
            // Drop unbuilt soft dependencies on the chosen candidate node
            std::vector<std::string> to_drop;
            for (const auto &d : soft_deps[candidate])
            {
                if (!emitted.count(d))
                    to_drop.push_back(d);
            }
            for (const auto &d : to_drop)
            {
                soft_deps[candidate].erase(d);
                adj[d].erase(candidate);
                in_degree[candidate]--;
            }
            if (in_degree[candidate] == 0)
            {
                ready.push(candidate);
            }
        }
        if (plan.execution_order.size() != needed.size())
        {
            std::ostringstream oss;
            oss << "Hard dependency cycle detected! Remaining nodes:\n";
            for (const auto &[id, deg] : in_degree)
            {
                if (deg > 0)
                {
                    oss << "  - " << id << " <- ";
                    for (const auto &dep : hard_deps[id])
                    {
                        if (in_degree[dep] > 0)
                            oss << dep << " ";
                    }
                    oss << "\n";
                }
            }
            throw std::runtime_error(oss.str());
        }
        std::map<std::string, PackageNode> filtered_nodes;
        for (const auto &id : plan.execution_order)
        {
            filtered_nodes[id] = std::move(plan.nodes[id]);
        }
        plan.nodes = std::move(filtered_nodes);
        return plan;
    }
} // namespace alfs::parser