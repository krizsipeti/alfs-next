#include "alfs/parser/DependencyResolver.hpp"
#include <toml++/toml.hpp>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <queue>
#include <map>
#include <algorithm>
#include <sstream>
#include <functional>
#include <limits>

namespace alfs::parser
{
    using namespace alfs::core;

    /// @brief Loads two-pass dependency rules from a TOML file.
    ///
    /// @param toml_path Path to the cycle-breaker rules file.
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

    /// @brief Resolves selected dependencies and produces a deterministic build plan.
    ///
    /// @param all_nodes Package nodes loaded from the configured books.
    /// @param config Profile, dependency, and package-selection settings.
    /// @return A build plan containing scheduled nodes and resolved direct dependencies.
    /// @throws std::runtime_error If the profile is invalid or a dependency cannot be resolved.
    BuildPlan DependencyResolver::resolve(
        const std::vector<PackageNode> &all_nodes,
        const DistroConfig &config) const
    {
        BuildPlan plan;
        if (!is_supported_profile(config.profile))
            throw std::runtime_error(
                "Unsupported build profile '" + config.profile +
                "'. Expected lfs, mlfs, glfs, blfs-lfs, blfs-mlfs, slfs-lfs, or slfs-mlfs.");
        if (std::any_of(config.selected_packages.begin(), config.selected_packages.end(),
                        [&](const std::string &package)
                        { return package.starts_with("glfs:") && config.profile != "glfs"; }))
        {
            throw std::runtime_error("GLFS selections require the glfs profile, which uses the MLFS base.");
        }
        if (config.jobs < 1)
            throw std::runtime_error("Build jobs must be a positive integer.");
        if (config.name.empty() || config.target_arch.empty())
            throw std::runtime_error("Distribution name and target architecture must not be empty.");
        if (config.init_system != "systemd" && config.init_system != "sysv")
            throw std::runtime_error("Init system must be either systemd or sysv.");
        if (!config.paper_size.empty() &&
            config.paper_size != "A4" && config.paper_size != "letter")
            throw std::runtime_error("Paper size must be either A4 or letter.");
        const BookSource base_book =
            profile_uses_mlfs_base(config.profile) ? BookSource::MLFS : BookSource::LFS;
        plan.distro_name = config.name;
        plan.profile = config.profile;
        plan.target_arch = config.target_arch;
        plan.init_system = config.init_system;

        std::unordered_map<std::string, std::vector<std::string>> xml_to_nodes;
        std::map<std::pair<BookSource, std::string>, std::string> book_xml_to_node;
        for (const auto &node : all_nodes)
        {
            auto existing_node = plan.nodes.find(node.node_id);
            if (existing_node == plan.nodes.end() ||
                (!existing_node->second.buildable && node.buildable))
                plan.nodes[node.node_id] = node;
            auto &candidates = xml_to_nodes[node.xml_id];
            if (std::find(candidates.begin(), candidates.end(), node.node_id) == candidates.end())
                candidates.push_back(node.node_id);
            const auto key = std::make_pair(node.book, node.xml_id);
            auto existing = book_xml_to_node.find(key);
            if (existing == book_xml_to_node.end() ||
                (!plan.nodes.at(existing->second).buildable && node.buildable))
                book_xml_to_node[key] = node.node_id;
        }

        std::unordered_map<std::string, std::set<std::pair<std::string, std::string>>>
            blfs_checksum_by_filename;
        for (const auto &node : all_nodes)
        {
            if (node.book != BookSource::BLFS)
                continue;
            for (const auto &artifact : node.artifacts)
            {
                if (artifact.filename.empty() ||
                    artifact.hash_algo.empty() ||
                    artifact.checksum.empty())
                    continue;
                blfs_checksum_by_filename[artifact.filename].insert(
                    {artifact.hash_algo, artifact.checksum});
            }
        }

        for (auto &[node_id, node] : plan.nodes)
        {
            (void)node_id;
            if (node.book != BookSource::GLFS)
                continue;
            for (auto &artifact : node.artifacts)
            {
                if (!artifact.checksum.empty())
                    continue;
                if (artifact.filename.empty())
                    continue;
                const auto match = blfs_checksum_by_filename.find(artifact.filename);
                if (match == blfs_checksum_by_filename.end() || match->second.size() != 1)
                    continue;
                const auto &[hash_algo, checksum] = *match->second.begin();
                artifact.hash_algo = hash_algo;
                artifact.checksum = checksum;
            }
        }

        auto resolve_id = [&](const std::string &raw, const PackageNode *source = nullptr) -> std::string
        {
            if (plan.nodes.find(raw) != plan.nodes.end())
                return raw;
            if (raw.find(':') != std::string::npos)
                return "";
            if (source)
            {
                if (auto it = book_xml_to_node.find({source->book, raw}); it != book_xml_to_node.end())
                    return it->second;
            }
            if (auto it = xml_to_nodes.find(raw); it != xml_to_nodes.end())
            {
                if (it->second.size() == 1)
                    return it->second.front();
                const auto base_candidate = std::find_if(
                    it->second.begin(), it->second.end(),
                    [&](const std::string &candidate)
                    {
                        const auto node = plan.nodes.find(candidate);
                        return node != plan.nodes.end() &&
                               node->second.book == base_book &&
                               node->second.buildable;
                    });
                if (base_candidate != it->second.end())
                    return *base_candidate;
                std::ostringstream message;
                message << "Ambiguous dependency reference '" << raw << "'";
                if (source)
                    message << " from " << source->node_id;
                message << "; qualify the reference with its book. Candidates:";
                for (const auto &candidate : it->second)
                    message << " " << candidate;
                throw std::runtime_error(message.str());
            }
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

                if (!rule.extra_configure_flags.empty())
                {
                    for (auto &step : pass1.steps)
                    {
                        for (auto &command : step.commands)
                        {
                            if (step.role != CommandRole::Configure &&
                                command.find("./configure") == std::string::npos &&
                                command.find("meson setup") == std::string::npos &&
                                command.find("cmake ") == std::string::npos &&
                                command.find("cmake\t") == std::string::npos &&
                                !command.starts_with("cmake"))
                                continue;

                            size_t end = command.size();
                            while (end > 0 &&
                                   (command[end - 1] == ' ' || command[end - 1] == '\t' ||
                                    command[end - 1] == '\r' || command[end - 1] == '\n'))
                                --end;
                            command.resize(end);
                            if (command.empty())
                                continue;
                            command += command.back() == '\\' ? "\n    " : " ";
                            for (size_t flag_index = 0;
                                 flag_index < rule.extra_configure_flags.size();
                                 ++flag_index)
                            {
                                if (flag_index > 0)
                                    command += ' ';
                                command += '\'';
                                for (const char character :
                                     rule.extra_configure_flags[flag_index])
                                {
                                    if (character == '\'')
                                        command += "'\\''";
                                    else
                                        command += character;
                                }
                                command += '\'';
                            }
                        }
                    }
                }

                const PackageNode &before_node = plan.nodes.at(rule.before);
                auto matches_target = [&](const std::string &dep)
                {
                    return dep == rule.target || resolve_id(dep, &before_node) == rule.target;
                };

                pass1.dependencies.required.erase(
                    std::remove_if(pass1.dependencies.required.begin(), pass1.dependencies.required.end(), matches_target),
                    pass1.dependencies.required.end());
                pass1.dependencies.recommended.clear();
                pass1.dependencies.optional.clear();

                plan.nodes[pass1.node_id] = std::move(pass1);
                auto &target_node = plan.nodes[rule.target];

                auto rewrite_to_pass1 = [&](std::vector<std::string> &deps)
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
            }
        }

        // 2. Collect transitive closure of needed packages
        std::unordered_set<std::string> needed;
        std::queue<std::string> worklist;

        {
            bool found_base = false;
            for (const auto &node : all_nodes)
            {
                if (node.book == base_book && node.buildable && node.auto_schedule)
                {
                    worklist.push(node.node_id);
                    found_base = true;
                }
            }
            if (!found_base)
            {
                throw std::runtime_error(
                    "No " + std::string(base_book == BookSource::LFS ? "LFS" : "MLFS") +
                    " build steps were found; cannot create a base system plan.");
            }
        }

        std::unordered_set<std::string> selected_packages;
        for (const auto &sel : config.selected_packages)
        {
            std::string resolved = resolve_id(sel);
            if (resolved.empty())
                throw std::runtime_error("Selected package '" + sel + "' was not found in the loaded books.");
            if (!plan.nodes.at(resolved).buildable)
                throw std::runtime_error("Selected section '" + sel + "' has no executable build steps.");
            if ((plan.nodes.at(resolved).book == BookSource::LFS ||
                 plan.nodes.at(resolved).book == BookSource::MLFS) &&
                plan.nodes.at(resolved).book != base_book)
                throw std::runtime_error(
                    "Selected package '" + sel + "' belongs to the inactive LFS/MLFS base; "
                    "choose the matching profile instead.");
            selected_packages.insert(resolved);
            worklist.push(resolved);
        }

        while (!worklist.empty())
        {
            std::string curr = worklist.front();
            worklist.pop();
            if (!needed.insert(curr).second)
                continue;

            const auto &node = plan.nodes.at(curr);
            auto enqueue_list = [&](const std::vector<std::string> &list,
                                    const std::string &kind,
                                    bool required)
            {
                for (const auto &dep : list)
                {
                    std::string resolved = resolve_id(dep, &node);
                    if (resolved.empty())
                    {
                        const std::string message = "Unresolved " + kind + " reference '" + dep +
                                                    "' from " + node.node_id;
                        if (required)
                            throw std::runtime_error(message);
                        plan.warnings.push_back(message);
                        continue;
                    }
                    if (!plan.nodes.at(resolved).buildable)
                    {
                        plan.warnings.push_back("Dependency reference '" + dep + "' from " + node.node_id +
                                                " points to a non-buildable book section and was not scheduled.");
                        continue;
                    }
                    if (needed.find(resolved) == needed.end())
                        worklist.push(resolved);
                }
            };

            enqueue_list(node.dependencies.required, "required dependency", true);
            if (config.include_recommended)
                enqueue_list(node.dependencies.recommended, "recommended dependency", false);
            if (config.include_optional)
                enqueue_list(node.dependencies.optional, "optional dependency", false);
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
                std::string dep = resolve_id(raw, &node);
                if (dep.empty())
                    throw std::runtime_error("Unresolved dependency '" + raw + "' from " + node.node_id);
                if (!plan.nodes.at(dep).buildable)
                    continue;
                if (needed.count(dep) && dep != id)
                    hard_deps[id].insert(dep);
            }
            if (config.include_recommended)
            {
                for (const auto &raw : node.dependencies.recommended)
                {
                    std::string dep = resolve_id(raw, &node);
                    if (dep.empty())
                        continue;
                    if (!plan.nodes.at(dep).buildable)
                        continue;
                    if (needed.count(dep) && dep != id && !hard_deps[id].count(dep))
                        soft_deps[id].insert(dep);
                }
            }
            if (config.include_optional)
            {
                for (const auto &raw : node.dependencies.optional)
                {
                    std::string dep = resolve_id(raw, &node);
                    if (dep.empty())
                        continue;
                    if (!plan.nodes.at(dep).buildable)
                        continue;
                    if (needed.count(dep) && dep != id && !hard_deps[id].count(dep))
                        soft_deps[id].insert(dep);
                }
            }
        }

        std::string previous_base_node;
        std::string last_base_node;
        for (const auto &node : all_nodes)
        {
            if (node.book != base_book || !node.buildable || !node.auto_schedule ||
                !needed.count(node.node_id))
                continue;
            if (!previous_base_node.empty())
                hard_deps[node.node_id].insert(previous_base_node);
            previous_base_node = node.node_id;
            last_base_node = node.node_id;
        }
        if (!last_base_node.empty())
        {
            for (const auto &id : needed)
            {
                if (plan.nodes.at(id).book != base_book)
                    hard_deps[id].insert(last_base_node);
            }
        }

        // 4. Kahn's topological sort with iterative soft-edge cycle relaxation
        std::unordered_map<std::string, int> in_degree;
        for (const auto &id : needed)
            in_degree[id] = 0;

        std::unordered_map<std::string, std::unordered_set<std::string>> hard_adj;
        for (const auto &id : needed)
        {
            for (const auto &dep : hard_deps[id])
            {
                if (adj[dep].insert(id).second)
                    in_degree[id]++;
                hard_adj[dep].insert(id);
            }
            for (const auto &dep : soft_deps[id])
            {
                if (adj[dep].insert(id).second)
                    in_degree[id]++;
            }
        }

        auto compare_ready = [&](const std::string &left, const std::string &right)
        {
            const bool left_selected = selected_packages.count(left) != 0;
            const bool right_selected = selected_packages.count(right) != 0;
            if (left_selected != right_selected)
                return left_selected;
            return left > right;
        };
        std::priority_queue<std::string, std::vector<std::string>, decltype(compare_ready)>
            ready(compare_ready);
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

            // Queue stalled at a dependency cycle; remove one cyclic soft edge.
            std::string candidate;
            std::string dependency_to_drop;

            std::vector<std::string> remaining;
            for (const auto &id : needed)
            {
                if (!emitted.count(id))
                    remaining.push_back(id);
            }
            std::sort(remaining.begin(), remaining.end());

            auto path_exists = [&](const std::string &start, const std::string &target)
            {
                std::vector<std::string> pending{start};
                std::unordered_set<std::string> visited;
                while (!pending.empty())
                {
                    std::string current = std::move(pending.back());
                    pending.pop_back();
                    if (current == target)
                        return true;
                    if (!visited.insert(current).second)
                        continue;
                    for (const auto &next : adj[current])
                    {
                        if (!emitted.count(next))
                            pending.push_back(next);
                    }
                }
                return false;
            };

            for (const auto &id : remaining)
            {
                std::vector<std::string> soft_dependencies(
                    soft_deps[id].begin(), soft_deps[id].end());
                std::sort(soft_dependencies.begin(), soft_dependencies.end());
                for (const auto &dependency : soft_dependencies)
                {
                    if (!emitted.count(dependency) && path_exists(id, dependency))
                    {
                        candidate = id;
                        dependency_to_drop = dependency;
                        break;
                    }
                }
                if (!candidate.empty())
                    break;
            }
            if (candidate.empty())
            {
                // Only true hard-only cycles remain
                break;
            }
            soft_deps[candidate].erase(dependency_to_drop);
            adj[dependency_to_drop].erase(candidate);
            in_degree[candidate]--;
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

        std::unordered_map<std::string, std::unordered_set<std::string>> hard_dependents;
        for (const auto &[dependent, dependencies] : hard_deps)
        {
            for (const auto &dependency : dependencies)
                hard_dependents[dependency].insert(dependent);
        }
        std::unordered_set<std::string> movable_selections;
        for (const auto &selected : selected_packages)
        {
            std::vector<std::string> pending{selected};
            std::unordered_set<std::string> visited{selected};
            bool has_unselected_hard_dependent = false;
            while (!pending.empty() && !has_unselected_hard_dependent)
            {
                const std::string current = std::move(pending.back());
                pending.pop_back();
                for (const auto &dependent : hard_dependents[current])
                {
                    if (!visited.insert(dependent).second)
                        continue;
                    if (!selected_packages.count(dependent))
                    {
                        has_unselected_hard_dependent = true;
                        break;
                    }
                    pending.push_back(dependent);
                }
            }
            if (!has_unselected_hard_dependent)
                movable_selections.insert(selected);
        }
        if (!movable_selections.empty())
        {
            std::vector<std::string> reordered;
            std::vector<std::string> selected_at_end;
            for (const auto &id : plan.execution_order)
            {
                if (movable_selections.count(id))
                    selected_at_end.push_back(id);
                else
                    reordered.push_back(id);
            }
            reordered.insert(reordered.end(), selected_at_end.begin(), selected_at_end.end());
            plan.execution_order = std::move(reordered);
        }

        std::map<std::string, PackageNode> filtered_nodes;
        for (const auto &id : plan.execution_order)
        {
            std::set<std::string> resolved_dependencies(
                hard_deps[id].begin(), hard_deps[id].end());
            resolved_dependencies.insert(soft_deps[id].begin(), soft_deps[id].end());
            plan.nodes.at(id).resolved_dependencies.assign(
                resolved_dependencies.begin(), resolved_dependencies.end());
            filtered_nodes[id] = std::move(plan.nodes[id]);
        }
        plan.nodes = std::move(filtered_nodes);
        return plan;
    }
} // namespace alfs::parser