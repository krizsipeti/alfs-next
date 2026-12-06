#include "alfs/tui/PackageBrowserState.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string_view>

namespace alfs::tui
{
namespace
{
    constexpr std::array<core::BookSource, 5> kBookSources = {
        core::BookSource::LFS,
        core::BookSource::MLFS,
        core::BookSource::BLFS,
        core::BookSource::GLFS,
        core::BookSource::SLFS};
    constexpr std::array<std::string_view, 5> kBookNames = {
        "LFS", "MLFS", "BLFS", "GLFS", "SLFS"};

    /// @brief Performs an unsigned-character-safe case-insensitive substring search.
    /// @param text Text to inspect.
    /// @param query Query to find.
    /// @return True when query occurs in text.
    /// @throws None.
    bool contains_case_insensitive(std::string_view text, std::string_view query)
    {
        return std::search(
                   text.begin(), text.end(), query.begin(), query.end(),
                   [](unsigned char left, unsigned char right)
                   {
                       return std::tolower(left) == std::tolower(right);
                   }) != text.end();
    }
}

PackageBrowserState::PackageBrowserState(
    const std::vector<core::PackageNode> &available_packages,
    const std::vector<std::string> &selected_packages,
    bool include_recommended,
    bool include_optional)
    : available_packages_(available_packages),
      include_recommended_(include_recommended),
      include_optional_(include_optional)
{
    for (const std::string &selected : selected_packages)
    {
        if (!selected.starts_with("lfs:") && !selected.starts_with("mlfs:"))
            selected_set.insert(selected);
    }
    for (std::size_t package_index = 0;
         package_index < available_packages_.size();
         ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable)
            continue;
        package_indexes_by_node_id_.emplace(package.node_id, package_index);
        package_indexes_by_xml_id_[package.xml_id].push_back(package_index);
    }
    for (std::size_t book_index = 0; book_index < kBookSources.size(); ++book_index)
        build_book_tree(book_index);
    rebuild_lists();
}

void PackageBrowserState::build_book_tree(std::size_t book_index)
{
    package_trees[book_index] = {};
    for (std::size_t package_index = 0;
         package_index < available_packages_.size();
         ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable || package.book != kBookSources[book_index])
            continue;
        PackageMenuNode *folder = &package_trees[book_index];
        for (const std::string &title : package.menu_path)
        {
            auto child = std::find_if(
                folder->children.begin(), folder->children.end(),
                [&title](const PackageMenuNode &candidate)
                { return candidate.title == title; });
            if (child == folder->children.end())
            {
                folder->children.push_back({title, {}, {}});
                child = std::prev(folder->children.end());
            }
            folder = &*child;
        }
        folder->package_indexes.push_back(package_index);
    }
}

const core::PackageNode *PackageBrowserState::resolve_package_reference(
    std::string_view reference,
    const core::PackageNode *source) const
{
    const auto node_match =
        package_indexes_by_node_id_.find(std::string(reference));
    if (node_match != package_indexes_by_node_id_.end())
        return &available_packages_[node_match->second];
    if (reference.find(':') != std::string_view::npos)
        return nullptr;

    const auto xml_matches =
        package_indexes_by_xml_id_.find(std::string(reference));
    if (xml_matches == package_indexes_by_xml_id_.end())
        return nullptr;
    if (source)
    {
        for (const std::size_t index : xml_matches->second)
        {
            if (available_packages_[index].book == source->book)
                return &available_packages_[index];
        }
    }
    if (xml_matches->second.size() == 1)
        return &available_packages_[xml_matches->second.front()];
    for (const std::size_t index : xml_matches->second)
    {
        const core::PackageNode &candidate = available_packages_[index];
        if (candidate.book == core::BookSource::LFS ||
            candidate.book == core::BookSource::MLFS)
            return &candidate;
    }
    return nullptr;
}

void PackageBrowserState::recompute_implied()
{
    implied_set.clear();
    required_by.clear();
    for (const std::string &selected_id : selected_set)
    {
        const core::PackageNode *root =
            resolve_package_reference(selected_id, nullptr);
        if (root == nullptr)
            continue;
        const std::size_t root_index =
            package_indexes_by_node_id_.at(root->node_id);
        std::vector<std::size_t> pending = {root_index};
        std::unordered_set<std::size_t> visited = {root_index};
        while (!pending.empty())
        {
            const std::size_t current_index = pending.back();
            pending.pop_back();
            const core::PackageNode &current =
                available_packages_[current_index];
            auto follow_dependencies =
                [&](const std::vector<std::string> &references)
            {
                for (const std::string &reference : references)
                {
                    const core::PackageNode *dependency =
                        resolve_package_reference(reference, &current);
                    if (dependency == nullptr)
                        continue;
                    required_by[dependency->node_id].insert(root->node_id);
                    if (!selected_set.contains(dependency->node_id))
                        implied_set.insert(dependency->node_id);
                    const std::size_t dependency_index =
                        package_indexes_by_node_id_.at(dependency->node_id);
                    if (visited.insert(dependency_index).second)
                        pending.push_back(dependency_index);
                }
            };
            follow_dependencies(current.dependencies.required);
            if (include_recommended_)
                follow_dependencies(current.dependencies.recommended);
            if (include_optional_)
                follow_dependencies(current.dependencies.optional);
        }
    }
}

void PackageBrowserState::set_include_recommended(bool enabled)
{
    include_recommended_ = enabled;
    rebuild_lists();
}

void PackageBrowserState::set_include_optional(bool enabled)
{
    include_optional_ = enabled;
    rebuild_lists();
}

void PackageBrowserState::set_search_query(const std::string &query)
{
    if (search_query.empty() && !query.empty())
    {
        saved_navigation_stacks_ = navigation_stacks;
        saved_selected_indexes_ = selected_indexes;
        search_navigation_saved_ = true;
    }
    else if (!search_query.empty() && query.empty() &&
             search_navigation_saved_)
    {
        navigation_stacks = saved_navigation_stacks_;
        selected_indexes = saved_selected_indexes_;
        search_navigation_saved_ = false;
    }
    search_query = query;
    rebuild_lists();
}

void PackageBrowserState::clear_search()
{
    set_search_query({});
}

bool PackageBrowserState::toggle_package(const core::PackageNode &package)
{
    if (is_base_package(package))
        return false;
    if (selected_set.erase(package.node_id) > 0)
    {
        rebuild_lists();
        return true;
    }
    selected_set.insert(package.node_id);
    rebuild_lists();
    return true;
}

bool PackageBrowserState::is_base_package(const core::PackageNode &package) const
{
    return package.book == core::BookSource::LFS ||
           package.book == core::BookSource::MLFS;
}

/// @brief Sums estimates for base packages and the active selection closure.
///
/// @return Estimated SBU for all active base, selected, and implied packages.
/// @throws None.
double PackageBrowserState::selected_estimated_sbu() const
{
    double total = 0.0;
    for (const core::PackageNode &package : available_packages_)
    {
        if (package.buildable &&
            (is_base_package(package) ||
             selected_set.contains(package.node_id) ||
             implied_set.contains(package.node_id)))
        {
            total += package.estimated_sbu;
        }
    }
    return total;
}

/// @brief Sums disk estimates for base packages and the active selection closure.
///
/// @return Estimated installed disk space in megabytes.
/// @throws None.
double PackageBrowserState::selected_estimated_disk_mb() const
{
    double total = 0.0;
    for (const core::PackageNode &package : available_packages_)
    {
        if (package.buildable &&
            (is_base_package(package) ||
             selected_set.contains(package.node_id) ||
             implied_set.contains(package.node_id)))
        {
            total += package.estimated_disk_mb;
        }
    }
    return total;
}

bool PackageBrowserState::is_explicitly_selected(std::string_view node_id) const
{
    return selected_set.contains(std::string(node_id));
}

bool PackageBrowserState::is_implied(std::string_view node_id) const
{
    return implied_set.contains(std::string(node_id));
}

std::string PackageBrowserState::package_title(
    const core::PackageNode &package)
{
    return package.name.empty() ? package.xml_id : package.name;
}

std::string PackageBrowserState::package_path(
    const core::PackageNode &package)
{
    std::string path;
    for (const std::string &title : package.menu_path)
    {
        if (!path.empty())
            path += " / ";
        path += title;
    }
    return path;
}

std::string PackageBrowserState::package_marker(
    const core::PackageNode &package) const
{
    if (is_base_package(package))
        return "[BASE] ";
    if (selected_set.contains(package.node_id))
        return "[X] ";
    if (implied_set.contains(package.node_id))
        return "[DEP] ";
    return "[ ] ";
}

void PackageBrowserState::navigate_up(std::size_t book_index)
{
    if (navigation_stacks[book_index].empty())
        return;
    const PackageMenuNode *previous_folder =
        navigation_stacks[book_index].back();
    navigation_stacks[book_index].pop_back();
    rebuild_lists();
    const auto folder = std::find_if(
        menu_entries[book_index].begin(),
        menu_entries[book_index].end(),
        [previous_folder](const PackageMenuEntry &entry)
        {
            return entry.is_submenu && entry.submenu == previous_folder;
        });
    if (folder != menu_entries[book_index].end())
    {
        selected_indexes[book_index] = static_cast<int>(
            std::distance(menu_entries[book_index].begin(), folder));
    }
}

bool PackageBrowserState::open_selected_folder(std::size_t book_index)
{
    const int selected_index = selected_indexes[book_index];
    if (selected_index < 0 ||
        selected_index >= static_cast<int>(menu_entries[book_index].size()))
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

std::pair<std::size_t, std::size_t> PackageBrowserState::folder_counts(
    const PackageMenuNode *folder) const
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

std::vector<std::string> PackageBrowserState::required_by_roots(
    std::string_view node_id) const
{
    std::vector<std::string> parents;
    const auto requiring = required_by.find(std::string(node_id));
    if (requiring == required_by.end())
        return parents;
    parents.assign(requiring->second.begin(), requiring->second.end());
    std::sort(parents.begin(), parents.end());
    return parents;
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
            menu_entries[book_index].push_back(
                {nullptr, 0, false, true});
            display_labels[book_index].push_back("[..] Back to parent");
        }
        for (const PackageMenuNode &child : folder->children)
        {
            menu_entries[book_index].push_back(
                {&child, 0, true, false});
            display_labels[book_index].push_back("[+] " + child.title);
        }
        for (const std::size_t package_index : folder->package_indexes)
        {
            const core::PackageNode &package =
                available_packages_[package_index];
            menu_entries[book_index].push_back(
                {nullptr, package_index, false, false});
            display_labels[book_index].push_back(
                package_marker(package) + package_title(package));
        }
    }
    else
    {
        for (std::size_t package_index = 0;
             package_index < available_packages_.size();
             ++package_index)
        {
            const core::PackageNode &package =
                available_packages_[package_index];
            if (!package.buildable || package.book != kBookSources[book_index])
                continue;
            if (show_selected_only &&
                !selected_set.contains(package.node_id) &&
                !implied_set.contains(package.node_id))
                continue;
            if (!search_query.empty())
            {
                bool matches =
                    contains_case_insensitive(package.node_id, search_query) ||
                    contains_case_insensitive(package.name, search_query);
                for (const std::string &title : package.menu_path)
                    matches = matches ||
                              contains_case_insensitive(title, search_query);
                if (!matches)
                    continue;
            }
            menu_entries[book_index].push_back(
                {nullptr, package_index, false, false});
            const std::string path = package_path(package);
            const std::string display_title =
                path.empty()
                    ? package_title(package)
                    : path + " / " + package_title(package);
            display_labels[book_index].push_back(
                package_marker(package) + display_title);
        }
    }
    if (selected_indexes[book_index] >=
        static_cast<int>(display_labels[book_index].size()))
    {
        selected_indexes[book_index] = std::max(
            0,
            static_cast<int>(display_labels[book_index].size()) - 1);
    }
}

void PackageBrowserState::rebuild_lists()
{
    recompute_implied();
    std::array<std::size_t, 5> selected_counts = {};
    for (const core::PackageNode &package : available_packages_)
    {
        if (!selected_set.contains(package.node_id) ||
            is_base_package(package))
            continue;
        const auto book = std::find(
            kBookSources.begin(), kBookSources.end(), package.book);
        if (book != kBookSources.end())
            ++selected_counts[static_cast<std::size_t>(
                std::distance(kBookSources.begin(), book))];
    }
    for (std::size_t book_index = 0;
         book_index < kBookNames.size();
         ++book_index)
    {
        book_tab_labels[book_index] =
            std::to_string(book_index + 1) + ":" +
            std::string(kBookNames[book_index]);
        if (selected_counts[book_index] > 0)
        {
            book_tab_labels[book_index] +=
                "(" + std::to_string(selected_counts[book_index]) + ")";
        }
        rebuild_book_list(book_index);
    }
}

} // namespace alfs::tui
