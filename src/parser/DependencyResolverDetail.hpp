#pragma once

/// @file
/// @brief Internal declarations shared by the DependencyResolver*.cpp files; not installed.

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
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

/// @brief Helpers shared between the DependencyResolver implementation files.
namespace detail
{

/// @brief Node identifier of the BLFS Xorg build environment page.
inline const std::string kXorgEnvId = "blfs:xorg-env";

/// @brief Node identifier of the BLFS "Bash Shell Startup Files" page.
inline const std::string kShellStartupId = "blfs:postlfs-config-profile";

/// @brief Adjacency sets keyed by node identifier.
using EdgeMap = std::unordered_map<std::string, std::unordered_set<std::string>>;

/// @brief Identifies the virtual mail-provider dependency in all supported forms.
///
/// @param reference Dependency reference extracted from a book.
/// @return True when the reference names the virtual server-mail section.
/// @throws None.
bool is_server_mail_reference(std::string_view reference);

/// @brief Tests whether a dependency list contains a reference to a node.
///
/// @param dependencies Raw dependency references of one node.
/// @param target Fully qualified node ID to look for.
/// @param resolve Resolver for unqualified references.
/// @return True when any reference resolves to @p target.
/// @throws std::runtime_error If @p resolve throws for an ambiguous reference.
bool references_node(const std::vector<std::string> &dependencies, const std::string &target,
                     const std::function<std::string(const std::string &)> &resolve);

/// @brief Detects whether any build step references an Xorg environment variable.
///
/// @param node Package node whose commands are scanned.
/// @return True when any step command references XORG_PREFIX or XORG_CONFIG.
/// @throws None.
bool node_references_xorg_environment(const core::PackageNode &node);

/// @brief Splits a selection into its package and optional group member.
///
/// @param selection Selection such as `blfs:xorg7-lib` or `blfs:xorg7-lib/libX11`.
/// @return Package reference and member name (empty for a whole package).
/// @throws None.
std::pair<std::string, std::string> split_member_selection(const std::string &selection);

/// @brief Adds `mkdir -p /etc/sudoers.d` to steps that write a sudoers drop-in.
///
/// @details `blfs:xorg-env` may run before `blfs:sudo` (or without it in the
/// plan), so `/etc/sudoers.d` is not guaranteed to exist yet.
///
/// @param node Package node to patch.
/// @throws None.
void ensure_sudoers_directory(core::PackageNode &node);

/// @brief Keeps only the chosen members of a grouped package.
///
/// @param group Grouped package node to trim.
/// @param chosen Member names to keep.
/// @throws None.
void keep_group_members(core::PackageNode &group, const std::set<std::string> &chosen);

} // namespace detail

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
    /// @param resolver Resolver holding the cycle-breaker, optional-flag, and arch rules.
    /// @param config Profile and package-selection settings.
    /// @param target Processor the plan builds for; must outlive the resolution.
    /// @throws None.
    Resolution(const DependencyResolver &resolver, const core::DistroConfig &config,
               const core::ArchTarget &target);

    /// @brief Runs every phase.
    /// @param all_nodes Package nodes loaded from the configured books.
    /// @return Plan with scheduled nodes in build order (optional-flag rules not yet applied).
    /// @throws std::runtime_error If a reference cannot be resolved or a hard cycle exists.
    core::BuildPlan run(const std::vector<core::PackageNode> &all_nodes);

private:
    void index_nodes(const std::vector<core::PackageNode> &all_nodes);
    void fill_glfs_checksums(const std::vector<core::PackageNode> &all_nodes);
    std::string resolve_id(const std::string &raw, const core::PackageNode *source = nullptr) const;
    std::string resolve_virtual_provider(const std::string &raw, const std::string &provider,
                                         const core::PackageNode *source) const;
    std::string choose_candidate(const std::string &raw, const std::vector<std::string> &candidates,
                                 const core::PackageNode *source) const;
    bool references_with_classes(const core::PackageNode &from, const std::string &target) const;
    bool cycle_path_active(const CycleBreakRule &rule) const;
    void warn_manual_placeholders();
    void apply_cycle_breakers();
    void apply_cycle_breaker(const CycleBreakRule &rule);
    void enqueue_dependencies(const core::PackageNode &node, std::queue<std::string> &queue);
    std::string unsupported_reason(const std::string &id);
    bool skips_unsupported(const core::PackageNode &node, const std::string &resolved,
                           const std::string &kind, bool required);
    void schedule_base_system(const std::vector<core::PackageNode> &all_nodes);
    void schedule_selections();
    void drain_worklist();
    void schedule_full_passes();
    void schedule_xorg_environment();
    void schedule_shell_startup_files();
    void build_edges(const std::vector<core::PackageNode> &all_nodes);
    void add_reference_edges(const std::string &id, const core::PackageNode &node);
    void sort_topologically();
    bool path_exists(const std::string &start, const std::string &target) const;
    std::string relax_soft_cycle();
    [[noreturn]] void throw_hard_cycle();
    void move_selections_last();
    void trim_partial_groups();
    void keep_scheduled_nodes();

    const DependencyResolver &resolver_;
    const core::DistroConfig &config_;
    const core::ArchTarget &target_;
    core::BookSource base_book_;
    core::BuildPlan plan_;

    /// @brief Section ids (and page names) to every node that defines them.
    std::unordered_map<std::string, std::vector<std::string>> xml_to_nodes_;
    /// @brief (book, section id or page name) to the preferred node.
    std::map<std::pair<core::BookSource, std::string>, std::string> book_xml_to_node_;
    /// @brief Reduced pass-1 nodes and the full node that must follow them.
    std::vector<std::pair<std::string, std::string>> active_cycle_splits_;

    /// @brief Why a package cannot be built for the target (empty: it can), by node ID.
    std::unordered_map<std::string, std::string> unsupported_;
    /// @brief Packages whose `unsupported_reason` is being worked out.
    std::unordered_set<std::string> checking_;
    /// @brief How often `unsupported_reason` answered for a package still being worked out.
    std::size_t provisional_answers_ = 0;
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
    detail::EdgeMap ordering_only_deps_;

    detail::EdgeMap hard_deps_;
    detail::EdgeMap soft_deps_;
    /// @brief Soft edges that come only from optional references; these are
    ///        the first ones dropped when a soft cycle has to be relaxed.
    detail::EdgeMap optional_only_deps_;
    /// @brief dependency -> dependents, for the topological sort.
    detail::EdgeMap adj_;
    std::unordered_map<std::string, int> in_degree_;
    std::unordered_set<std::string> emitted_;
};

} // namespace alfs::parser
