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
#include <cctype>
#include <string>
#include <string_view>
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
            return reference == "server-mail" ||
                   reference == "blfs:server-mail" ||
                   reference == "glfs:server-mail" ||
                   reference == "slfs:server-mail";
        }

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
        ConfigureInvocation find_configure_invocation(
            const std::string &command,
            std::size_t from,
            const CycleBreakRule &rule)
        {
            ConfigureInvocation result;
            const auto consider =
                [&](std::size_t position,
                    const std::vector<std::string> &flags,
                    bool is_meson)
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
            consider(core::find_cmake_configure_invocation(command, from),
                     rule.cmake_flags, false);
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
        std::size_t find_invocation_boundary(
            const std::string &command,
            std::size_t start)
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
                    if (index + 2 < command.size() &&
                        command[index + 1] == '\r' &&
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
                    (character == '&' && index + 1 < command.size() &&
                     command[index + 1] == '&'))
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
        std::size_t inject_into_invocation(
            std::string &command,
            const ConfigureInvocation &invocation,
            const CycleBreakRule &rule)
        {
            const std::size_t invocation_start = invocation.start;
            const std::size_t boundary =
                find_invocation_boundary(command, invocation_start);
            const std::vector<std::string> &flags =
                invocation.flags->empty() ? rule.extra_configure_flags
                                          : *invocation.flags;
            if (flags.empty())
                return boundary;

            const std::string_view invocation_command(
                command.data() + invocation_start,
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
                       (command[source_end - 1] == ' ' ||
                        command[source_end - 1] == '\t' ||
                        command[source_end - 1] == '\r' ||
                        command[source_end - 1] == '\n'))
                {
                    --source_end;
                }
                if (source_end >= invocation_start + 3 &&
                    command.compare(source_end - 2, 2, "..") == 0 &&
                    (command[source_end - 3] == ' ' ||
                     command[source_end - 3] == '\t' ||
                     command[source_end - 3] == '\r' ||
                     command[source_end - 3] == '\n'))
                {
                    command.insert(source_end - 2, flags_to_insert + " ");
                    return boundary + flags_to_insert.size() + 1;
                }
            }

            std::size_t insertion = boundary;
            while (insertion > invocation_start &&
                   (command[insertion - 1] == ' ' ||
                    command[insertion - 1] == '\t' ||
                    command[insertion - 1] == '\r'))
            {
                --insertion;
            }
            std::string inserted;
            if (boundary == command.size() &&
                insertion > invocation_start &&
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
        bool inject_configure_flags(
            std::string &command,
            const CycleBreakRule &rule,
            bool all_invocations)
        {
            bool found = false;
            std::size_t cursor = 0;
            while (cursor < command.size())
            {
                const ConfigureInvocation invocation =
                    find_configure_invocation(command, cursor, rule);
                if (invocation.start == std::string::npos)
                    break;
                found = true;
                cursor = inject_into_invocation(command, invocation, rule);
                if (!all_invocations)
                    break;
            }
            return found;
        }

        /// @brief Tests whether a dependency list contains a reference to a node.
        ///
        /// @param dependencies Raw dependency references of one node.
        /// @param target Fully qualified node ID to look for.
        /// @param resolve Resolver for unqualified references.
        /// @return True when any reference resolves to @p target.
        /// @throws std::runtime_error If @p resolve throws for an ambiguous reference.
        bool references_node(
            const std::vector<std::string> &dependencies,
            const std::string &target,
            const std::function<std::string(const std::string &)> &resolve)
        {
            return std::any_of(
                dependencies.begin(), dependencies.end(),
                [&](const std::string &dependency)
                {
                    return dependency == target || resolve(dependency) == target;
                });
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
                while ((position = command.find(name, position)) !=
                       std::string_view::npos)
                {
                    if (position > 0 && command[position - 1] == '$')
                        return true;
                    if (position > 1 && command[position - 2] == '$' &&
                        command[position - 1] == '{')
                        return true;
                    ++position;
                }
                return false;
            };

            return references_name("XORG_PREFIX") ||
                   references_name("XORG_CONFIG");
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
                    const auto read_flags =
                        [&](const char *key, std::vector<std::string> &destination)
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
                    read_flags(
                        "extra_configure_flags", rule.extra_configure_flags);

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
        if (config.mta != "" && config.mta != "postfix" &&
            config.mta != "sendmail" && config.mta != "exim")
            throw std::runtime_error(
                "MTA must be empty, postfix, sendmail, or exim.");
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
        // External links (`ulink`) name rendered pages such as x7lib.html,
        // whose basename can differ from the section id (xorg7-lib). Register
        // those page names as aliases unless they collide with a real id.
        for (const auto &node : all_nodes)
        {
            if (node.html_name.empty() || xml_to_nodes.count(node.html_name))
                continue;
            const auto key = std::make_pair(node.book, node.html_name);
            if (!book_xml_to_node.count(key))
                book_xml_to_node[key] = node.node_id;
        }
        for (const auto &node : all_nodes)
        {
            if (node.html_name.empty())
                continue;
            auto &candidates = xml_to_nodes[node.html_name];
            if (std::find(candidates.begin(), candidates.end(), node.node_id) == candidates.end() &&
                std::none_of(candidates.begin(), candidates.end(),
                             [&](const std::string &candidate)
                             { return plan.nodes.at(candidate).xml_id == node.html_name; }))
                candidates.push_back(node.node_id);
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
            if (is_server_mail_reference(raw))
            {
                if (config.mta.empty())
                    return "";

                std::vector<std::string> candidate_ids;
                const auto add_candidate = [&](std::string_view book_prefix)
                {
                    if (book_prefix.empty())
                        return;
                    const std::string candidate =
                        std::string(book_prefix) + ":" + config.mta;
                    if (std::find(
                            candidate_ids.begin(), candidate_ids.end(),
                            candidate) == candidate_ids.end())
                        candidate_ids.push_back(candidate);
                };
                const std::size_t raw_separator = raw.find(':');
                if (raw_separator != std::string::npos)
                    add_candidate(std::string_view(raw).substr(0, raw_separator));
                if (source)
                {
                    const std::size_t source_separator =
                        source->node_id.find(':');
                    if (source_separator != std::string::npos)
                    {
                        add_candidate(std::string_view(source->node_id)
                                          .substr(0, source_separator));
                    }
                }
                add_candidate("blfs");

                std::string non_buildable_candidate;
                for (const std::string &candidate : candidate_ids)
                {
                    const auto found = plan.nodes.find(candidate);
                    if (found == plan.nodes.end())
                        continue;
                    if (found->second.buildable)
                        return candidate;
                    if (non_buildable_candidate.empty())
                        non_buildable_candidate = candidate;
                }
                return non_buildable_candidate;
            }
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

                // Narrow the remaining candidates by profile: the inactive
                // LFS/MLFS base and (outside the glfs profile) GLFS can never
                // be scheduled, so they must not make a reference ambiguous.
                // Within the glfs profile GLFS is the preferred companion
                // book; otherwise BLFS is.
                std::vector<std::string> usable;
                for (const auto &candidate : it->second)
                {
                    const auto node = plan.nodes.find(candidate);
                    if (node == plan.nodes.end())
                        continue;
                    const BookSource book = node->second.book;
                    if ((book == BookSource::LFS || book == BookSource::MLFS) &&
                        book != base_book)
                        continue;
                    if (book == BookSource::GLFS && config.profile != "glfs")
                        continue;
                    usable.push_back(candidate);
                }
                if (usable.size() == 1)
                    return usable.front();
                const BookSource preferred_companion =
                    config.profile == "glfs" ? BookSource::GLFS : BookSource::BLFS;
                std::vector<std::string> preferred;
                for (const auto &candidate : usable)
                {
                    const auto &node = plan.nodes.at(candidate);
                    if (node.book == preferred_companion && node.buildable)
                        preferred.push_back(candidate);
                }
                if (preferred.size() == 1)
                    return preferred.front();
                // Fall back to the only candidate that can actually be built.
                std::vector<std::string> buildable;
                for (const auto &candidate : usable)
                {
                    if (plan.nodes.at(candidate).buildable)
                        buildable.push_back(candidate);
                }
                if (preferred.empty() && buildable.size() == 1)
                    return buildable.front();
                // Non-buildable sections (chapter intros, dependency lists) are
                // never scheduled, so any of them yields the same warning.
                if (buildable.empty() && !usable.empty())
                {
                    const auto companion = std::find_if(
                        usable.begin(), usable.end(),
                        [&](const std::string &candidate)
                        { return plan.nodes.at(candidate).book == preferred_companion; });
                    return companion != usable.end() ? *companion : usable.front();
                }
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

        // 1. Apply explicit 2-pass cycle breaker rules from cycle_breakers.toml.
        //    A rule only fires when the cycle is actually active for the
        //    configured dependency classes: `before` must reference `target`
        //    through an enabled edge. Otherwise the rule would schedule a
        //    needless reduced pass-1 build.
        std::vector<std::pair<std::string, std::string>> active_cycle_splits;
        for (const auto &rule : cycle_rules_)
        {
            if (plan.nodes.find(rule.target) == plan.nodes.end() ||
                plan.nodes.find(rule.before) == plan.nodes.end())
                continue;

            const PackageNode &original_before = plan.nodes.at(rule.before);
            const auto resolve_from_before = [&](const std::string &dependency)
            {
                return resolve_id(dependency, &original_before);
            };
            const bool cycle_active =
                references_node(original_before.dependencies.required,
                                rule.target, resolve_from_before) ||
                (config.include_recommended &&
                 references_node(original_before.dependencies.recommended,
                                 rule.target, resolve_from_before)) ||
                (config.include_optional &&
                 references_node(original_before.dependencies.optional,
                                 rule.target, resolve_from_before));
            // The rewrite below only redirects *direct* references from the
            // target to the pass-1 node, so the rule is only meaningful when
            // the target really references `before`. Without that edge there
            // is no cycle, and stripping `target` from the pass-1 node would
            // merely build a crippled copy of `before`.
            const PackageNode &original_target = plan.nodes.at(rule.target);
            const auto resolve_from_target = [&](const std::string &dependency)
            {
                return resolve_id(dependency, &original_target);
            };
            const bool target_needs_before =
                references_node(original_target.dependencies.required,
                                rule.before, resolve_from_target) ||
                (config.include_recommended &&
                 references_node(original_target.dependencies.recommended,
                                 rule.before, resolve_from_target)) ||
                (config.include_optional &&
                 references_node(original_target.dependencies.optional,
                                 rule.before, resolve_from_target)) ||
                (plan.nodes.count(rule.pass1_id) &&
                 references_node(original_target.dependencies.required,
                                 rule.pass1_id, resolve_from_target));
            if (!cycle_active || !target_needs_before)
                continue;

            PackageNode pass1 = plan.nodes.count(rule.pass1_id)
                                    ? plan.nodes[rule.pass1_id]
                                    : plan.nodes[rule.before];
            pass1.node_id = rule.pass1_id;
            pass1.pass = 1;

            const bool all_invocations = rule.configure_target == "all";
            bool primary_seen = false;
            for (auto &step : pass1.steps)
            {
                for (auto &command : step.commands)
                {
                    if (primary_seen && !all_invocations)
                        break;
                    primary_seen =
                        inject_configure_flags(command, rule, all_invocations) ||
                        primary_seen;
                }
                if (primary_seen && !all_invocations)
                    break;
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
            active_cycle_splits.emplace_back(rule.pass1_id, rule.before);
        }

        // 2. Collect transitive closure of needed packages
        std::unordered_set<std::string> needed;
        std::queue<std::string> worklist;

        auto enqueue_dependencies =
            [&](const PackageNode &node, std::queue<std::string> &queue)
        {
            auto enqueue_list = [&](const std::vector<std::string> &list,
                                    const std::string &kind,
                                    bool required)
            {
                for (const auto &dep : list)
                {
                    std::string resolved = resolve_id(dep, &node);
                    if (resolved.empty())
                    {
                        const std::string message =
                            "Unresolved " + kind + " reference '" + dep +
                            "' from " + node.node_id;
                        if (required &&
                            !(config.mta.empty() &&
                              is_server_mail_reference(dep)))
                            throw std::runtime_error(message);
                        plan.warnings.push_back(message);
                        continue;
                    }
                    if (!plan.nodes.at(resolved).buildable)
                    {
                        plan.warnings.push_back(
                            "Dependency reference '" + dep + "' from " +
                            node.node_id +
                            " points to a non-buildable book section and was not scheduled.");
                        continue;
                    }
                    if (needed.find(resolved) == needed.end())
                        queue.push(resolved);
                }
            };

            enqueue_list(node.dependencies.required, "required dependency", true);
            if (config.include_recommended)
                enqueue_list(
                    node.dependencies.recommended,
                    "recommended dependency",
                    false);
            if (config.include_optional)
                enqueue_list(
                    node.dependencies.optional,
                    "optional dependency",
                    false);
            // Post-install (runtime) dependencies are scheduled with the same
            // class rules but never add an ordering edge (see step 3).
            enqueue_list(node.dependencies.runtime_required,
                         "required runtime dependency", false);
            if (config.include_recommended)
                enqueue_list(node.dependencies.runtime_recommended,
                             "recommended runtime dependency", false);
            if (config.include_optional)
                enqueue_list(node.dependencies.runtime_optional,
                             "optional runtime dependency", false);
        };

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
        // Partial selections of grouped packages ("blfs:xorg7-lib/libX11").
        std::map<std::string, std::set<std::string>> member_selections;
        std::unordered_set<std::string> fully_selected;
        for (const auto &raw_selection : config.selected_packages)
        {
            std::string sel = raw_selection;
            std::string member_name;
            const std::size_t book_separator = sel.find(':');
            const std::size_t member_separator = sel.find(
                kGroupMemberSeparator,
                book_separator == std::string::npos ? 0 : book_separator + 1);
            if (member_separator != std::string::npos)
            {
                member_name = sel.substr(member_separator + 1);
                sel.resize(member_separator);
            }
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
            if (!member_name.empty())
            {
                const auto members = group_members(plan.nodes.at(resolved));
                const bool known = std::any_of(
                    members.begin(), members.end(),
                    [&](const GroupMember &member)
                    { return member.name == member_name || member.label == member_name; });
                if (!known)
                    throw std::runtime_error(
                        "Selected package '" + raw_selection + "' names no member of " +
                        resolved + ".");
                for (const GroupMember &member : members)
                {
                    if (member.name == member_name || member.label == member_name)
                        member_selections[resolved].insert(member.name);
                }
            }
            else
            {
                fully_selected.insert(resolved);
            }
            selected_packages.insert(resolved);
            worklist.push(resolved);
        }

        const auto drain_worklist = [&]()
        {
            while (!worklist.empty())
            {
                std::string curr = worklist.front();
                worklist.pop();
                if (!needed.insert(curr).second)
                    continue;

                const auto &node = plan.nodes.at(curr);
                enqueue_dependencies(node, worklist);
            }
        };
        drain_worklist();

        // A pass-1 node is a reduced bootstrap build. Whenever one is
        // scheduled, the complete package must follow it so the final system
        // does not silently keep the feature-reduced variant. Repeat until no
        // further pass-1 node pulls in its full counterpart.
        for (bool added = true; added;)
        {
            added = false;
            for (const auto &[pass1_id, full_id] : active_cycle_splits)
            {
                if (needed.count(pass1_id) && !needed.count(full_id) &&
                    plan.nodes.at(full_id).buildable)
                {
                    worklist.push(full_id);
                    added = true;
                }
            }
            drain_worklist();
        }

        const std::string xorg_env_id = "blfs:xorg-env";
        const auto xorg_node_it = plan.nodes.find(xorg_env_id);
        const bool xorg_env_available =
            xorg_node_it != plan.nodes.end() && xorg_node_it->second.buildable;
        bool inject_xorg_env_dependency = false;
        if (xorg_env_available)
        {
            for (const auto &id : needed)
            {
                if (id == xorg_env_id)
                    continue;
                const auto node_it = plan.nodes.find(id);
                if (node_it == plan.nodes.end())
                    continue;
                if (node_references_xorg_environment(node_it->second))
                {
                    inject_xorg_env_dependency = true;
                    break;
                }
            }
        }

        if (inject_xorg_env_dependency)
        {
            if (needed.insert(xorg_env_id).second)
            {
                std::queue<std::string> xorg_worklist;
                const auto &xorg_node = plan.nodes.at(xorg_env_id);
                enqueue_dependencies(xorg_node, xorg_worklist);
                while (!xorg_worklist.empty())
                {
                    std::string curr = xorg_worklist.front();
                    xorg_worklist.pop();
                    if (!needed.insert(curr).second)
                        continue;
                    const auto curr_it = plan.nodes.find(curr);
                    if (curr_it == plan.nodes.end())
                        continue;
                    enqueue_dependencies(curr_it->second, xorg_worklist);
                }
            }

            if (needed.count("blfs:sudo") == 0)
            {
                auto &xorg_node = plan.nodes.at(xorg_env_id);
                for (auto &step : xorg_node.steps)
                {
                    const bool writes_sudoers_dropin = std::any_of(
                        step.commands.begin(),
                        step.commands.end(),
                        [](const std::string &command)
                        {
                            return command.find("/etc/sudoers.d") !=
                                   std::string::npos;
                        });
                    if (!writes_sudoers_dropin)
                        continue;

                    const bool already_creates_dir = std::any_of(
                        step.commands.begin(),
                        step.commands.end(),
                        [](const std::string &command)
                        {
                            return command.find("mkdir -p /etc/sudoers.d") !=
                                   std::string::npos;
                        });
                    if (!already_creates_dir)
                    {
                        step.commands.insert(
                            step.commands.begin(), "mkdir -p /etc/sudoers.d");
                    }
                }
            }
        }

        // 3. Build adjacency graph (dep -> dependent)
        std::unordered_map<std::string, std::unordered_set<std::string>> adj;
        std::unordered_map<std::string, std::unordered_set<std::string>> hard_deps;
        std::unordered_map<std::string, std::unordered_set<std::string>> soft_deps;
        // Soft edges that come only from optional references; these are the
        // first ones dropped when a soft cycle has to be relaxed.
        std::unordered_map<std::string, std::unordered_set<std::string>> optional_only_deps;

        for (const auto &id : needed)
        {
            const auto &node = plan.nodes.at(id);
            if (inject_xorg_env_dependency && id != xorg_env_id &&
                node_references_xorg_environment(node))
            {
                hard_deps[id].insert(xorg_env_id);
            }
            for (const auto &raw : node.dependencies.required)
            {
                std::string dep = resolve_id(raw, &node);
                if (dep.empty())
                {
                    if (config.mta.empty() &&
                        is_server_mail_reference(raw))
                        continue;
                    throw std::runtime_error("Unresolved dependency '" + raw + "' from " + node.node_id);
                }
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
                    if (needed.count(dep) && dep != id && !hard_deps[id].count(dep) &&
                        soft_deps[id].insert(dep).second)
                        optional_only_deps[id].insert(dep);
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

            // Prefer relaxing optional edges before recommended ones so the
            // stronger "recommended" ordering survives whenever possible.
            for (const bool optional_pass : {true, false})
            {
                for (const auto &id : remaining)
                {
                    std::vector<std::string> soft_dependencies;
                    for (const auto &dependency : soft_deps[id])
                    {
                        const bool optional_edge =
                            optional_only_deps[id].count(dependency) != 0;
                        if (optional_edge == optional_pass)
                            soft_dependencies.push_back(dependency);
                    }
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
                if (!candidate.empty())
                    break;
            }
            if (candidate.empty())
            {
                // Only true hard-only cycles remain
                break;
            }
            plan.warnings.push_back(
                "Dependency cycle relaxed: " + candidate + " is built before its " +
                (optional_only_deps[candidate].count(dependency_to_drop)
                     ? "optional"
                     : "recommended") +
                " dependency " + dependency_to_drop + ".");
            soft_deps[candidate].erase(dependency_to_drop);
            optional_only_deps[candidate].erase(dependency_to_drop);
            adj[dependency_to_drop].erase(candidate);
            in_degree[candidate]--;
            if (in_degree[candidate] == 0)
            {
                ready.push(candidate);
            }
        }
        if (plan.execution_order.size() != needed.size())
        {
            // Locate one concrete hard cycle among the blocked nodes so the
            // message names the packages that need a cycle_breakers.toml rule
            // instead of listing every node that is merely waiting behind it.
            std::vector<std::string> blocked;
            for (const auto &id : needed)
            {
                if (!emitted.count(id))
                    blocked.push_back(id);
            }
            std::sort(blocked.begin(), blocked.end());
            std::vector<std::string> cycle;
            {
                std::unordered_map<std::string, int> state;
                std::vector<std::string> stack;
                std::function<bool(const std::string &)> visit =
                    [&](const std::string &id) -> bool
                {
                    state[id] = 1;
                    stack.push_back(id);
                    std::vector<std::string> dependencies(
                        hard_deps[id].begin(), hard_deps[id].end());
                    std::sort(dependencies.begin(), dependencies.end());
                    for (const auto &dependency : dependencies)
                    {
                        if (emitted.count(dependency))
                            continue;
                        if (state[dependency] == 1)
                        {
                            const auto first =
                                std::find(stack.begin(), stack.end(), dependency);
                            cycle.assign(first, stack.end());
                            cycle.push_back(dependency);
                            return true;
                        }
                        if (state[dependency] == 0 && visit(dependency))
                            return true;
                    }
                    stack.pop_back();
                    state[id] = 2;
                    return false;
                };
                for (const auto &id : blocked)
                {
                    if (state[id] == 0 && visit(id))
                        break;
                }
            }

            std::ostringstream oss;
            oss << "Hard dependency cycle detected!";
            if (!cycle.empty())
            {
                oss << "\n  Cycle (package -> required dependency): ";
                for (std::size_t index = 0; index < cycle.size(); ++index)
                    oss << (index == 0 ? "" : " -> ") << cycle[index];
                oss << "\n  Add a [[break]] rule to rules/cycle_breakers.toml that builds "
                       "one of these packages in a reduced pass 1 first.";
            }
            oss << "\nBlocked nodes:\n";
            for (const auto &id : blocked)
            {
                oss << "  - " << id << " <- ";
                std::vector<std::string> dependencies(
                    hard_deps[id].begin(), hard_deps[id].end());
                std::sort(dependencies.begin(), dependencies.end());
                for (const auto &dep : dependencies)
                {
                    if (!emitted.count(dep))
                        oss << dep << " ";
                }
                oss << "\n";
            }
            throw std::runtime_error(oss.str());
        }

        // Every edge that survived cycle relaxation constrains the final
        // order, so soft dependents must be considered as well: moving a
        // selection behind an unselected package that recommends it would
        // build that package without its recommended dependency.
        std::unordered_map<std::string, std::unordered_set<std::string>> hard_dependents;
        for (const auto &[dependent, dependencies] : hard_deps)
        {
            for (const auto &dependency : dependencies)
                hard_dependents[dependency].insert(dependent);
        }
        for (const auto &[dependent, dependencies] : soft_deps)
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

        // Build only the chosen members of a partially selected group, unless
        // the whole group is selected or another scheduled package depends on it.
        for (const auto &[group_id, chosen] : member_selections)
        {
            if (fully_selected.count(group_id))
                continue;
            const bool needed_in_full = std::any_of(
                needed.begin(), needed.end(),
                [&](const std::string &id)
                {
                    return id != group_id &&
                           (hard_deps[id].count(group_id) || soft_deps[id].count(group_id));
                });
            if (needed_in_full)
            {
                plan.warnings.push_back(
                    group_id + " is built completely because other packages depend on it.");
                continue;
            }
            PackageNode &group = plan.nodes.at(group_id);
            const std::vector<GroupMember> members = group_members(group);
            std::set<std::string> dropped_units;
            std::set<int> kept_artifacts;
            std::set<int> dropped_artifacts;
            for (const GroupMember &member : members)
            {
                const bool keep = chosen.count(member.name) != 0;
                if (!keep)
                    dropped_units.insert(member.unit_file);
                if (member.artifact_index >= 0)
                    (keep ? kept_artifacts : dropped_artifacts).insert(member.artifact_index);
            }
            std::erase_if(group.steps, [&](const BuildStep &step)
            {
                if (!step.resume_unit.starts_with("package:"))
                    return false;
                std::string file = step.resume_unit.substr(8);
                if (const auto phase = file.find(":phase-"); phase != std::string::npos)
                    file.resize(phase);
                return dropped_units.count(file) != 0;
            });
            std::vector<SourceArtifact> remaining_artifacts;
            for (std::size_t index = 0; index < group.artifacts.size(); ++index)
            {
                const int artifact = static_cast<int>(index);
                if (!dropped_artifacts.count(artifact) || kept_artifacts.count(artifact))
                    remaining_artifacts.push_back(std::move(group.artifacts[index]));
            }
            group.artifacts = std::move(remaining_artifacts);
            group.selected_subpackages.assign(chosen.begin(), chosen.end());
        }

        std::map<std::string, PackageNode> filtered_nodes;
        for (const auto &id : plan.execution_order)
        {
            std::set<std::string> resolved_dependencies(
                hard_deps[id].begin(), hard_deps[id].end());
            resolved_dependencies.insert(soft_deps[id].begin(), soft_deps[id].end());
            plan.nodes.at(id).resolved_dependencies.assign(
                resolved_dependencies.begin(), resolved_dependencies.end());
            {
                PackageNode &planned = plan.nodes.at(id);
                std::set<std::string> runtime_dependencies;
                const auto add_runtime = [&](const std::vector<std::string> &references)
                {
                    for (const auto &reference : references)
                    {
                        const std::string resolved = resolve_id(reference, &planned);
                        if (!resolved.empty() && resolved != id && needed.count(resolved))
                            runtime_dependencies.insert(resolved);
                    }
                };
                add_runtime(planned.dependencies.runtime_required);
                if (config.include_recommended)
                    add_runtime(planned.dependencies.runtime_recommended);
                if (config.include_optional)
                    add_runtime(planned.dependencies.runtime_optional);
                planned.resolved_runtime_dependencies.assign(
                    runtime_dependencies.begin(), runtime_dependencies.end());
            }
            filtered_nodes[id] = std::move(plan.nodes[id]);
        }
        plan.nodes = std::move(filtered_nodes);
        optional_flag_rules_.apply(plan);
        return plan;
    }
} // namespace alfs::parser