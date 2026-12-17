#include "alfs/core/BookSource.hpp"
#include "alfs/tui/PackageBrowserState.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <stdexcept>
#include <string_view>

#include "PackageBrowserStateDetail.hpp"

namespace alfs::tui
{
namespace
{
/// @brief Performs an unsigned-character-safe case-insensitive substring search.
/// @param text Text to inspect.
/// @param query Query to find.
/// @return True when query occurs in text.
/// @throws None.
bool contains_case_insensitive(std::string_view text, std::string_view query)
{
    return std::search(text.begin(), text.end(), query.begin(), query.end(),
                       [](unsigned char left, unsigned char right)
                       { return std::tolower(left) == std::tolower(right); }) != text.end();
}
} // namespace

using namespace detail;

void PackageBrowserState::navigate_up(std::size_t book_index)
{
    if (navigation_stacks[book_index].empty())
        return;
    const PackageMenuNode *previous_folder = navigation_stacks[book_index].back();
    navigation_stacks[book_index].pop_back();
    rebuild_lists();
    const auto folder =
        std::find_if(menu_entries[book_index].begin(), menu_entries[book_index].end(),
                     [previous_folder](const PackageMenuEntry &entry)
                     { return entry.is_submenu && entry.submenu == previous_folder; });
    if (folder != menu_entries[book_index].end())
    {
        selected_indexes[book_index] =
            static_cast<int>(std::distance(menu_entries[book_index].begin(), folder));
    }
}

bool PackageBrowserState::open_selected_folder(std::size_t book_index)
{
    const int selected_index = selected_indexes[book_index];
    if (selected_index < 0 || selected_index >= static_cast<int>(menu_entries[book_index].size()))
        return false;
    const PackageMenuEntry &entry =
        menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    if (!entry.is_submenu)
        return false;
    navigation_stacks[book_index].push_back(entry.submenu);
    selected_indexes[book_index] = 0;
    rebuild_lists();
    return true;
}

/// @brief Applies an explicit selection change to all eligible descendants of a folder.
///
/// The package list is rebuilt after the change so markers and dependency closure stay current.
///
/// @param book_index Index of the book tab containing the focused row.
/// @param selected Whether to select or deselect descendant packages.
/// @return Number of packages whose selection state changed.
/// @throws None.
std::size_t PackageBrowserState::set_folder_selected(std::size_t book_index, bool selected)
{
    if (book_index >= menu_entries.size() || !search_query.empty() || show_selected_only)
        return 0;

    const int selected_index = selected_indexes[book_index];
    if (selected_index < 0 || selected_index >= static_cast<int>(menu_entries[book_index].size()))
        return 0;

    const PackageMenuEntry &entry =
        menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    // A focused folder (or grouped package) is the scope; on a plain row the
    // currently opened folder is, but never the whole book root.
    const PackageMenuNode *scope = nullptr;
    if (entry.is_submenu && entry.submenu != nullptr)
        scope = entry.submenu;
    else if (!navigation_stacks[book_index].empty())
        scope = navigation_stacks[book_index].back();
    if (scope == nullptr)
        return 0;

    std::size_t modified_count = 0;
    const auto apply = [&](const core::PackageNode &package)
    {
        if (!package.buildable || is_base_package(package))
            return;
        const SelectionState before = package_selection(package);
        clear_group_selection(package);
        if (selected)
            selected_set.insert(package.node_id);
        modified_count += (before == SelectionState::Full) != selected ? 1 : 0;
    };
    if (scope->is_group())
    {
        apply(available_packages_[scope->group_package_index]);
        rebuild_lists();
        return modified_count;
    }
    std::vector<const PackageMenuNode *> pending = {scope};
    while (!pending.empty())
    {
        const PackageMenuNode *folder = pending.back();
        pending.pop_back();
        for (const std::size_t package_index : folder->package_indexes)
        {
            if (package_index < available_packages_.size())
                apply(available_packages_[package_index]);
        }
        for (const PackageMenuNode &child : folder->children)
            pending.push_back(&child);
    }

    rebuild_lists();
    return modified_count;
}

/// @brief Opens the hierarchical folder containing a package from a flat list.
///
/// Search and selected-only state are cleared without restoring stale saved navigation.
///
/// @param book_index Index of the book tab containing the package.
/// @param package_index Index of the package in the available package list.
/// @return True when the package row is found and focused.
/// @throws None.
bool PackageBrowserState::jump_to_package(std::size_t book_index, std::size_t package_index,
                                          int subpackage_index)
{
    if (book_index >= navigation_stacks.size() || package_index >= available_packages_.size())
        return false;

    const core::PackageNode &package = available_packages_[package_index];
    if (!package.buildable || package.book != book_source(book_index))
        return false;

    std::vector<const PackageMenuNode *> target_stack;
    const PackageMenuNode *folder = &package_trees[book_index];
    for (const std::string &title : package.menu_path)
    {
        const auto child = std::find_if(folder->children.begin(), folder->children.end(),
                                        [&title](const PackageMenuNode &candidate)
                                        { return candidate.title == title; });
        if (child == folder->children.end())
            return false;
        target_stack.push_back(&*child);
        folder = &*child;
    }
    if (std::find(folder->package_indexes.begin(), folder->package_indexes.end(), package_index) ==
        folder->package_indexes.end())
        return false;

    search_query.clear();
    show_selected_only = false;
    saved_navigation_stacks_ = {};
    saved_selected_indexes_ = {};
    search_navigation_saved_ = false;
    const auto group = group_nodes_.find(package_index);
    if (subpackage_index >= 0 && group != group_nodes_.end())
        target_stack.push_back(&group->second);
    navigation_stacks[book_index] = std::move(target_stack);
    rebuild_lists();

    const auto target_entry =
        std::find_if(menu_entries[book_index].begin(), menu_entries[book_index].end(),
                     [&](const PackageMenuEntry &entry)
                     {
                         if (entry.is_back || entry.package_index != package_index)
                             return false;
                         if (subpackage_index >= 0)
                             return entry.subpackage_index == subpackage_index;
                         return entry.is_submenu
                                    ? entry.submenu != nullptr &&
                                          entry.submenu->group_package_index == package_index
                                    : entry.subpackage_index < 0;
                     });
    if (target_entry == menu_entries[book_index].end())
        return false;
    selected_indexes[book_index] =
        static_cast<int>(std::distance(menu_entries[book_index].begin(), target_entry));
    return true;
}

std::string PackageBrowserState::breadcrumb(std::size_t book_index) const
{
    if (show_selected_only && !search_query.empty())
        return "[SELECTED ONLY] Search results";
    if (show_selected_only)
        return "[SELECTED ONLY]";
    if (!search_query.empty())
        return "Search results";
    if (navigation_stacks[book_index].empty())
        return "Browse by part and chapter";
    std::string breadcrumb;
    for (const PackageMenuNode *node : navigation_stacks[book_index])
    {
        if (!breadcrumb.empty())
            breadcrumb += " / ";
        breadcrumb += node->title;
    }
    return breadcrumb;
}

std::pair<std::size_t, std::size_t>
PackageBrowserState::folder_counts(const PackageMenuNode *folder) const
{
    std::size_t subfolder_count = 0;
    std::size_t package_count = 0;
    std::vector<const PackageMenuNode *> pending = {folder};
    while (!pending.empty())
    {
        const PackageMenuNode *current = pending.back();
        pending.pop_back();
        package_count += current->package_indexes.size();
        subfolder_count += current->children.size();
        for (const PackageMenuNode &child : current->children)
            pending.push_back(&child);
    }
    return {subfolder_count, package_count};
}

std::vector<std::string> PackageBrowserState::required_by_roots(std::string_view node_id) const
{
    std::vector<std::string> parents;
    const auto requiring = required_by.find(std::string(node_id));
    if (requiring == required_by.end())
        return parents;
    parents.assign(requiring->second.begin(), requiring->second.end());
    std::sort(parents.begin(), parents.end());
    return parents;
}

/// @brief Enumerates dependency paths from explicit selected roots to a package.
///
/// Required dependencies are always followed; recommended and optional links obey
/// the current browser settings. Cycles are excluded from each path.
///
/// @param target_node_id Fully qualified target ID or resolvable XML ID.
/// @param max_paths Maximum number of dependency chains to return.
/// @return Ordered paths from explicit roots to the target, capped at max_paths.
/// @throws None.
std::vector<std::vector<std::string>>
PackageBrowserState::dependency_paths_to(std::string_view target_node_id,
                                         std::size_t max_paths) const
{
    std::vector<std::vector<std::string>> paths;
    if (max_paths == 0)
        return paths;

    const core::PackageNode *target = resolve_package_reference(target_node_id, nullptr);
    if (target == nullptr)
        return paths;

    std::vector<std::string> selected_roots(selected_set.begin(), selected_set.end());
    std::sort(selected_roots.begin(), selected_roots.end());
    std::unordered_set<std::string> unique_paths;

    for (const std::string &selected_root : selected_roots)
    {
        if (paths.size() >= max_paths)
            break;
        const core::PackageNode *root =
            resolve_package_reference(selection_package_id(selected_root), nullptr);
        if (root == nullptr)
            continue;

        std::vector<std::string> current_path;
        std::unordered_set<std::size_t> on_path;
        const std::size_t root_index = package_indexes_by_node_id_.at(root->node_id);
        const auto visit = [&](const auto &self, std::size_t package_index) -> void
        {
            if (paths.size() >= max_paths)
                return;

            const core::PackageNode &current = available_packages_[package_index];
            current_path.push_back(current.node_id);
            if (current.node_id == target->node_id)
            {
                std::string path_key;
                for (const std::string &node_id : current_path)
                {
                    path_key.append(node_id);
                    path_key.push_back('\0');
                }
                if (unique_paths.insert(std::move(path_key)).second)
                    paths.push_back(current_path);
            }
            else
            {
                on_path.insert(package_index);
                const auto follow = [&](const std::vector<std::string> &references)
                {
                    for (const std::string &reference : references)
                    {
                        if (paths.size() >= max_paths)
                            break;
                        const core::PackageNode *dependency =
                            resolve_package_reference(reference, &current);
                        if (dependency == nullptr)
                            continue;
                        const std::size_t dependency_index =
                            package_indexes_by_node_id_.at(dependency->node_id);
                        if (!on_path.contains(dependency_index))
                            self(self, dependency_index);
                    }
                };
                follow(current.dependencies.required);
                follow(current.dependencies.runtime_required);
                if (include_recommended_)
                {
                    follow(current.dependencies.recommended);
                    follow(current.dependencies.runtime_recommended);
                }
                if (include_optional_)
                {
                    follow(current.dependencies.optional);
                    follow(current.dependencies.runtime_optional);
                }
                on_path.erase(package_index);
            }
            current_path.pop_back();
        };
        visit(visit, root_index);
    }
    return paths;
}

void PackageBrowserState::rebuild_book_list(std::size_t book_index)
{
    menu_entries[book_index].clear();
    display_labels[book_index].clear();
    if (search_query.empty() && !show_selected_only)
    {
        const PackageMenuNode *folder = &package_trees[book_index];
        if (!navigation_stacks[book_index].empty())
        {
            folder = navigation_stacks[book_index].back();
            menu_entries[book_index].push_back({nullptr, 0, false, true});
            display_labels[book_index].push_back("[..] Back to parent");
        }
        if (folder->is_group())
        {
            // Inside a grouped package: one row per member.
            const core::PackageNode &group = available_packages_[folder->group_package_index];
            const std::vector<core::GroupMember> &members = members_of(folder->group_package_index);
            const bool group_implied = implied_set.contains(group.node_id);
            for (std::size_t member = 0; member < members.size(); ++member)
            {
                menu_entries[book_index].push_back(
                    {nullptr, folder->group_package_index, false, false, static_cast<int>(member)});
                const std::string marker = is_member_selected(group, members[member]) ? "[X] "
                                           : group_implied                            ? "[DEP] "
                                                                                      : "[ ] ";
                display_labels[book_index].push_back(marker + members[member].label);
            }
        }
        else
        {
            for (const PackageMenuNode &child : folder->children)
            {
                menu_entries[book_index].push_back({&child, 0, true, false});
                display_labels[book_index].push_back(folder_label(child));
            }
            for (const std::size_t package_index : folder->package_indexes)
            {
                const core::PackageNode &package = available_packages_[package_index];
                const auto group = group_nodes_.find(package_index);
                if (group != group_nodes_.end())
                {
                    // Grouped packages open like folders, in book order.
                    menu_entries[book_index].push_back(
                        {&group->second, package_index, true, false});
                    display_labels[book_index].push_back(
                        implied_set.contains(package.node_id) &&
                                package_selection(package) == SelectionState::None
                            ? "[DEP] " + group->second.title + "  (" +
                                  std::to_string(members_of(package_index).size()) + " pkgs)"
                            : folder_label(group->second));
                    continue;
                }
                menu_entries[book_index].push_back({nullptr, package_index, false, false});
                display_labels[book_index].push_back(package_marker(package) +
                                                     package_title(package));
            }
        }
    }
    else
    {
        for (std::size_t package_index = 0; package_index < available_packages_.size();
             ++package_index)
        {
            const core::PackageNode &package = available_packages_[package_index];
            if (!package.buildable || package.book != book_source(book_index))
                continue;
            const std::vector<core::GroupMember> &members = members_of(package_index);
            const std::string path = package_path(package);
            const std::string display_title =
                path.empty() ? package_title(package) : path + " / " + package_title(package);
            const SelectionState state = package_selection(package);
            const bool package_listed =
                (!show_selected_only || state != SelectionState::None ||
                 implied_set.contains(package.node_id)) &&
                (search_query.empty() || contains_case_insensitive(package.node_id, search_query) ||
                 contains_case_insensitive(package.name, search_query) ||
                 std::any_of(package.menu_path.begin(), package.menu_path.end(),
                             [&](const std::string &title)
                             { return contains_case_insensitive(title, search_query); }));
            if (package_listed)
            {
                menu_entries[book_index].push_back({nullptr, package_index, false, false});
                display_labels[book_index].push_back(package_marker(package) + display_title);
            }
            // Members of grouped packages are listed individually: in search
            // results when their name matches, in the selected-only view when
            // only some members of the group are selected.
            for (std::size_t member = 0; member < members.size(); ++member)
            {
                const bool member_selected = is_member_selected(package, members[member]);
                const bool show_member =
                    !search_query.empty()
                        ? contains_case_insensitive(members[member].label, search_query) &&
                              (!show_selected_only || member_selected)
                        : state == SelectionState::Partial && member_selected;
                if (!show_member)
                    continue;
                menu_entries[book_index].push_back(
                    {nullptr, package_index, false, false, static_cast<int>(member)});
                display_labels[book_index].push_back(
                    std::string(member_selected                         ? "[X] "
                                : implied_set.contains(package.node_id) ? "[DEP] "
                                                                        : "[ ] ") +
                    display_title + " / " + members[member].label);
            }
        }
    }
    if (selected_indexes[book_index] >= static_cast<int>(display_labels[book_index].size()))
    {
        selected_indexes[book_index] =
            std::max(0, static_cast<int>(display_labels[book_index].size()) - 1);
    }
}

void PackageBrowserState::rebuild_lists()
{
    recompute_implied();
    std::array<std::size_t, kBookTabCount> selected_counts = {};
    for (const core::PackageNode &package : available_packages_)
    {
        if (package_selection(package) == SelectionState::None || is_base_package(package))
            continue;
        const auto *const book = std::ranges::find(kCompanionBooks, package.book);
        if (book != kCompanionBooks.end())
            ++selected_counts.at(
                static_cast<std::size_t>(std::distance(kCompanionBooks.begin(), book)) + 1);
    }
    for (std::size_t book_index = 0; book_index < kBookTabCount; ++book_index)
    {
        book_tab_labels[book_index] = std::to_string(book_index + 1) + ":" + book_name(book_index);
        if (selected_counts[book_index] > 0)
        {
            book_tab_labels[book_index] += "(" + std::to_string(selected_counts[book_index]) + ")";
        }
        rebuild_book_list(book_index);
    }
}

} // namespace alfs::tui
