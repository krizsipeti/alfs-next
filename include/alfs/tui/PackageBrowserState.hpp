#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/PackageNode.hpp"

#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace alfs::tui
{

/// @brief Number of package-book tabs: the base book (LFS or MLFS), BLFS, GLFS, SLFS, CUSTOM.
inline constexpr std::size_t kBookTabCount = 5;

/// @brief One folder in the hierarchical package menu.
struct PackageMenuNode
{
    std::string title;
    std::vector<PackageMenuNode> children;
    std::vector<std::size_t> package_indexes;
    /// @brief Package index when this folder is a grouped package (Xorg
    ///        Libraries, XCB Utilities, ...) whose members are listed inside.
    std::size_t group_package_index = std::numeric_limits<std::size_t>::max();

    /// @brief Tells whether the folder represents a grouped package.
    /// @return True for grouped-package folders.
    /// @throws None.
    [[nodiscard]] bool is_group() const
    {
        return group_package_index != std::numeric_limits<std::size_t>::max();
    }
};

/// @brief One navigable entry in a package menu.
struct PackageMenuEntry
{
    const PackageMenuNode *submenu = nullptr;
    std::size_t package_index = 0;
    bool is_submenu = false;
    bool is_back = false;
    /// @brief Member index inside the grouped package `package_index`, or -1.
    int subpackage_index = -1;
};

/// @brief Aggregated explicit-selection state of a folder or grouped package.
enum class SelectionState
{
    None,
    Partial,
    Full
};

/// @brief Separates a configured profile into its base system and add-on focus.
struct ProfileComponents
{
    std::string base_system;
    std::string book_focus;
};

/// @brief Decomposes a supported profile ID into its base system and book focus.
///
/// @param profile Profile ID such as `blfs-mlfs` or `glfs`.
/// @return Base system (`lfs` or `mlfs`) and book focus (`base`, `blfs`, `glfs`, or `slfs`).
/// @throws std::runtime_error If profile is not supported.
[[nodiscard]] ProfileComponents decompose_profile(std::string_view profile);

/// @brief Composes a valid profile ID and enforces the MLFS base for GLFS.
///
/// @param base_system Base system ID, either `lfs` or `mlfs`.
/// @param book_focus Add-on focus ID, one of `base`, `blfs`, `glfs`, or `slfs`.
/// @return Supported profile ID for DistroConfig.
/// @throws std::runtime_error If either input is unsupported.
[[nodiscard]] std::string compose_profile(std::string_view base_system,
                                          std::string_view book_focus);

/// @brief Testable package-tree, navigation, filtering, selection, and dependency state.
class PackageBrowserState
{
public:
    /// @brief Constructs package browser state and preselects non-base configured packages.
    ///
    /// @param available_packages Package nodes loaded from the configured books.
    /// @param selected_packages Explicit package IDs from the distribution configuration.
    /// @param include_recommended Initial recommended-dependency option.
    /// @param include_optional Initial optional-dependency option.
    /// @param mta Configured MTA provider for virtual server-mail references.
    /// @return No value.
    /// @throws None.
    PackageBrowserState(const std::vector<core::PackageNode> &available_packages,
                        const std::vector<std::string> &selected_packages, bool include_recommended,
                        bool include_optional, std::string mta = "postfix");

    /// @brief Re-indexes the package list after the caller replaced its contents.
    ///
    /// @details Used when the base book changes (LFS <-> MLFS): the vector
    /// passed to the constructor now holds the other base book. Explicit
    /// non-base selections, search text and dependency options are kept;
    /// navigation returns to the top of every book.
    /// @param base_book Book shown on the first tab (LFS or MLFS), even when
    ///        the list holds none of its nodes because the book is not fetched.
    /// @throws None.
    void reload_packages(core::BookSource base_book);

    /// @brief Returns the book listed on a tab.
    /// @param book_index Zero-based book tab index.
    /// @return The base book for tab 0, otherwise BLFS, GLFS, SLFS or Custom.
    /// @throws None.
    [[nodiscard]] core::BookSource book_source(std::size_t book_index) const;

    /// @brief Returns the upper-case name of the book on a tab.
    /// @param book_index Zero-based book tab index.
    /// @return `LFS` or `MLFS` for tab 0, otherwise `BLFS`, `GLFS`, `SLFS`,
    ///         `CUSTOM`, or `UNKNOWN` for an index past the last tab.
    /// @throws None.
    [[nodiscard]] std::string book_name(std::size_t book_index) const;

    /// @brief Recomputes dependencies and rebuilds every visible book list.
    /// @throws None.
    void rebuild_lists();

    /// @brief Recomputes explicit-root transitive dependency closure.
    /// @throws None.
    void recompute_implied();

    /// @brief Updates recommended-dependency closure behavior.
    /// @param enabled Whether recommended dependencies should be followed.
    /// @throws None.
    void set_include_recommended(bool enabled);

    /// @brief Updates optional-dependency closure behavior.
    /// @param enabled Whether optional dependencies should be followed.
    /// @throws None.
    void set_include_optional(bool enabled);

    /// @brief Updates the provider used when resolving virtual server-mail dependencies.
    ///
    /// @param mta Provider name, or empty to leave server-mail unresolved.
    /// @return No value.
    /// @throws None.
    void set_mta(std::string mta);

    /// @brief Updates search text and preserves/restores folder navigation around search mode.
    /// @param query New case-insensitive search query.
    /// @throws None.
    void set_search_query(const std::string &query);

    /// @brief Clears search text and restores the folder stacks saved before search began.
    /// @throws None.
    void clear_search();

    /// @brief Toggles an add-on package if it is not a profile-base package.
    /// @param package Node to toggle.
    /// @return True when selection state changed.
    /// @throws None.
    bool toggle_package(const core::PackageNode &package);

    /// @brief Toggles one member of a grouped package.
    ///
    /// @details Selecting every member collapses to selecting the whole group
    /// (its node ID); deselecting a member of a fully selected group keeps the
    /// other members as `<group>/<member>` selections.
    ///
    /// @param group Grouped package node.
    /// @param member_index Index into members_of() for the group.
    /// @return True when the selection changed.
    /// @throws None.
    bool toggle_member(const core::PackageNode &group, std::size_t member_index);

    /// @brief Returns the members of a grouped package (empty for others).
    /// @param package_index Index of the package in the available package list.
    /// @return Members in build order.
    /// @throws None.
    [[nodiscard]] const std::vector<core::GroupMember> &members_of(std::size_t package_index) const;

    /// @brief Returns the explicit selection state of a package or group.
    /// @param package Package to inspect.
    /// @return Full when selected (or every member selected), Partial when
    ///         only some members are selected, otherwise None.
    /// @throws None.
    [[nodiscard]] SelectionState package_selection(const core::PackageNode &package) const;

    /// @brief Tells whether one member of a group is selected.
    /// @param group Grouped package node.
    /// @param member Member to inspect.
    /// @return True when the whole group or this member is selected.
    /// @throws None.
    [[nodiscard]] bool is_member_selected(const core::PackageNode &group,
                                          const core::GroupMember &member) const;

    /// @brief Counts selected packages beneath a folder.
    /// @param folder Folder to inspect recursively (a group counts its members).
    /// @return Pair of (fully or partially selected, selectable) package counts
    ///         and the aggregated state.
    /// @throws None.
    [[nodiscard]] std::pair<std::pair<std::size_t, std::size_t>, SelectionState>
    folder_selection(const PackageMenuNode *folder) const;

    /// @brief Tests whether a package is protected by its LFS or MLFS base profile.
    /// @param package Package to inspect.
    /// @return True for LFS or MLFS base packages.
    /// @throws None.
    [[nodiscard]] static bool is_base_package(const core::PackageNode &package);

    /// @brief Sums estimates for base packages and the active selection closure.
    ///
    /// @return Estimated SBU for all active base, selected, and implied packages.
    /// @throws None.
    [[nodiscard]] double selected_estimated_sbu() const;

    /// @brief Sums disk estimates for base packages and the active selection closure.
    ///
    /// @return Estimated installed disk space in megabytes.
    /// @throws None.
    [[nodiscard]] double selected_estimated_disk_mb() const;

    /// @brief Returns whether a package ID is explicitly selected.
    /// @param node_id Package node identifier.
    /// @return True when explicitly selected.
    /// @throws None.
    [[nodiscard]] bool is_explicitly_selected(std::string_view node_id) const;

    /// @brief Returns whether a package ID is in the dependency closure.
    /// @param node_id Package node identifier.
    /// @return True when implied by an explicit selection.
    /// @throws None.
    [[nodiscard]] bool is_implied(std::string_view node_id) const;

    /// @brief Navigates one book to its parent folder.
    /// @param book_index Index of the book tab.
    /// @throws None.
    void navigate_up(std::size_t book_index);

    /// @brief Opens the currently selected folder in one book.
    /// @param book_index Index of the book tab.
    /// @return True when a folder was opened.
    /// @throws None.
    bool open_selected_folder(std::size_t book_index);

    /// @brief Selects or deselects every eligible package beneath the focused folder.
    ///
    /// Flat search and selected-only lists are not folder scopes and are left unchanged.
    ///
    /// @param book_index Index of the book tab containing the focused folder.
    /// @param selected True to select packages, or false to deselect them.
    /// @return Number of packages whose explicit selection state changed.
    /// @throws None.
    [[nodiscard]] std::size_t set_folder_selected(std::size_t book_index, bool selected);

    /// @brief Opens a package's actual hierarchical location from a flat package list.
    ///
    /// @param book_index Index of the book tab containing the package.
    /// @param package_index Index of the package in the available package list.
    /// @param subpackage_index Member of a grouped package to focus, or -1.
    /// @return True when the package row was found and focused.
    /// @throws None.
    bool jump_to_package(std::size_t book_index, std::size_t package_index,
                         int subpackage_index = -1);

    /// @brief Finds dependency chains from explicit selections to a target package.
    ///
    /// @param target_node_id Fully qualified target ID or resolvable XML ID.
    /// @param max_paths Maximum number of distinct discovered chains to return.
    /// @return Ordered paths from explicit roots through dependencies to the target.
    /// @throws None.
    [[nodiscard]] std::vector<std::vector<std::string>>
    dependency_paths_to(std::string_view target_node_id, std::size_t max_paths = 8) const;

    /// @brief Describes the active search, selected-only, or folder mode.
    /// @param book_index Index of the book tab.
    /// @return Breadcrumb text for rendering.
    /// @throws None.
    [[nodiscard]] std::string breadcrumb(std::size_t book_index) const;

    /// @brief Formats a package title for menus and inspectors.
    /// @param package Package to format.
    /// @return Package name or XML ID.
    /// @throws None.
    [[nodiscard]] static std::string package_title(const core::PackageNode &package);

    /// @brief Formats a package menu path.
    /// @param package Package to format.
    /// @return Slash-separated menu path.
    /// @throws None.
    [[nodiscard]] static std::string package_path(const core::PackageNode &package);

    /// @brief Returns the selection marker shown before a package title.
    /// @param package Package to inspect.
    /// @return `[BASE]`, `[X]`, `[DEP]`, or `[ ]` marker.
    /// @throws None.
    [[nodiscard]] std::string package_marker(const core::PackageNode &package) const;

    /// @brief Resolves a dependency reference in package-browser context.
    /// @param reference Fully qualified node ID or unqualified XML ID.
    /// @param source Package whose book should be preferred.
    /// @return Matching package, or nullptr.
    /// @throws None.
    [[nodiscard]] const core::PackageNode *
    resolve_package_reference(std::string_view reference, const core::PackageNode *source) const;

    /// @brief Counts subfolders and buildable packages beneath a folder.
    /// @param folder Folder to inspect recursively.
    /// @return Pair of subfolder count and buildable package count.
    /// @throws None.
    [[nodiscard]] static std::pair<std::size_t, std::size_t>
    folder_counts(const PackageMenuNode *folder);

    /// @brief Returns sorted explicit roots that pull in a package.
    /// @param node_id Package node identifier.
    /// @return Explicit root node IDs.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> required_by_roots(std::string_view node_id) const;

    std::string search_query;
    bool show_selected_only = false;
    std::unordered_set<std::string> selected_set;
    std::unordered_set<std::string> implied_set;
    std::unordered_map<std::string, std::unordered_set<std::string>> required_by;
    std::array<PackageMenuNode, kBookTabCount> package_trees;
    std::array<std::vector<const PackageMenuNode *>, kBookTabCount> navigation_stacks;
    std::array<std::vector<PackageMenuEntry>, kBookTabCount> menu_entries;
    std::array<std::vector<std::string>, kBookTabCount> display_labels;
    std::array<int, kBookTabCount> selected_indexes = {};
    std::vector<std::string> book_tab_labels = {"1:LFS", "2:BLFS", "3:GLFS", "4:SLFS", "5:CUSTOM"};

private:
    const std::vector<core::PackageNode> &available_packages_;
    bool include_recommended_;
    bool include_optional_;
    std::string mta_;
    /// @brief Base book shown on the first tab: MLFS when the list holds MLFS nodes, else LFS.
    core::BookSource base_book_ = core::BookSource::LFS;
    std::unordered_map<std::string, std::size_t> package_indexes_by_node_id_;
    std::unordered_map<std::string, std::vector<std::size_t>> package_indexes_by_xml_id_;
    std::array<std::vector<const PackageMenuNode *>, kBookTabCount> saved_navigation_stacks_;
    std::array<int, kBookTabCount> saved_selected_indexes_ = {};
    bool search_navigation_saved_ = false;
    /// @brief Folder nodes of grouped packages, keyed by package index.
    std::unordered_map<std::size_t, PackageMenuNode> group_nodes_;
    /// @brief Members of grouped packages, keyed by package index.
    std::unordered_map<std::size_t, std::vector<core::GroupMember>> group_members_;

    /// @brief Builds the label for a folder or grouped-package entry.
    /// @param folder Folder to describe.
    /// @return Selection marker, title, and (selected/total) counter.
    /// @throws None.
    [[nodiscard]] std::string folder_label(const PackageMenuNode &folder) const;

    /// @brief Adds the selection IDs of every member except one.
    /// @param group Grouped package node.
    /// @param excluded Member name to leave out.
    /// @throws None.
    void select_members_except(const core::PackageNode &group, const std::string &excluded);

    /// @brief Removes the group ID and every `<group>/<member>` ID.
    /// @param group Grouped package node.
    /// @return Number of removed IDs.
    /// @throws None.
    std::size_t clear_group_selection(const core::PackageNode &group);

    /// @brief Builds the node-ID and XML-ID indexes, grouped packages and book trees.
    /// @throws None.
    void index_packages();

    /// @brief Stores the hierarchy and package indexes for the supplied book.
    /// @param book_index Index of the book tab.
    /// @throws None.
    void build_book_tree(std::size_t book_index);

    /// @brief Rebuilds visible entries for one book tab.
    /// @param book_index Index of the book tab.
    /// @throws None.
    void rebuild_book_list(std::size_t book_index);

    /// @brief Lists the open folder of a book tab: a Back row below the top, then its
    ///        subfolders and packages, or the members of an opened grouped package.
    /// @param book_index Index of the book tab; its entries were cleared.
    /// @throws None.
    void list_folder(std::size_t book_index);

    /// @brief Lists the packages and group members of a book tab that match the search and
    ///        the selected-only filter, each with its menu path.
    /// @param book_index Index of the book tab; its entries were cleared.
    /// @throws None.
    void list_matching_packages(std::size_t book_index);
};

} // namespace alfs::tui
