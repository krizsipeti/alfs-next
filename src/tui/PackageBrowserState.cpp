#include "alfs/tui/PackageBrowserState.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <stdexcept>
#include <string_view>

namespace alfs::tui
{
namespace
{
    constexpr std::array<core::BookSource, 6> kBookSources = {
        core::BookSource::LFS,
        core::BookSource::MLFS,
        core::BookSource::BLFS,
        core::BookSource::GLFS,
        core::BookSource::SLFS,
        core::BookSource::Custom};
    constexpr std::array<std::string_view, 6> kBookNames = {
        "LFS", "MLFS", "BLFS", "GLFS", "SLFS", "CUSTOM"};

    /// @brief Identifies a virtual server-mail dependency reference.
    ///
    /// @param reference Fully qualified or unqualified book reference.
    /// @return True when the reference names server-mail.
    /// @throws None.
    bool is_server_mail_reference(std::string_view reference)
    {
        return reference == "server-mail" ||
               reference == "blfs:server-mail" ||
               reference == "glfs:server-mail" ||
               reference == "slfs:server-mail";
    }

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

/// @brief Converts each supported profile spelling to its independent selections.
///
/// @param profile Profile ID from the configuration.
/// @return Base system and add-on focus pair.
/// @throws std::runtime_error If the profile ID is unsupported.
ProfileComponents decompose_profile(std::string_view profile)
{
    if (profile == "lfs")
        return {"lfs", "base"};
    if (profile == "mlfs")
        return {"mlfs", "base"};
    if (profile == "glfs")
        return {"mlfs", "glfs"};
    if (profile == "blfs-lfs")
        return {"lfs", "blfs"};
    if (profile == "blfs-mlfs")
        return {"mlfs", "blfs"};
    if (profile == "slfs-lfs")
        return {"lfs", "slfs"};
    if (profile == "slfs-mlfs")
        return {"mlfs", "slfs"};
    throw std::runtime_error("Unsupported profile '" + std::string(profile) + "'.");
}

/// @brief Converts base-system and book-focus selections to a supported profile ID.
///
/// @param base_system Base system ID selected by the user.
/// @param book_focus Book focus selected by the user.
/// @return Supported profile ID, always using MLFS for GLFS.
/// @throws std::runtime_error If either selection is unsupported.
std::string compose_profile(
    std::string_view base_system,
    std::string_view book_focus)
{
    if (base_system != "lfs" && base_system != "mlfs")
        throw std::runtime_error("Unsupported base system '" + std::string(base_system) + "'.");
    if (book_focus == "base")
        return std::string(base_system);
    if (book_focus == "glfs")
        return "glfs";
    if (book_focus == "blfs" || book_focus == "slfs")
        return std::string(book_focus) + "-" + std::string(base_system);
    throw std::runtime_error("Unsupported book focus '" + std::string(book_focus) + "'.");
}

/// @brief Builds package indexes and initializes navigation and dependency closure.
///
/// @param available_packages Package nodes loaded from the configured books.
/// @param selected_packages Explicit package IDs from the distribution configuration.
/// @param include_recommended Initial recommended-dependency option.
/// @param include_optional Initial optional-dependency option.
/// @param mta Provider used for virtual server-mail dependency references.
/// @return No value.
/// @throws None.
PackageBrowserState::PackageBrowserState(
    const std::vector<core::PackageNode> &available_packages,
    const std::vector<std::string> &selected_packages,
    bool include_recommended,
    bool include_optional,
    std::string mta)
    : available_packages_(available_packages),
      include_recommended_(include_recommended),
      include_optional_(include_optional),
      mta_(std::move(mta))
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
    // Rendered page names (x7lib.html -> xorg7-lib) are what external ulink
    // references use; register them unless a real section id already exists.
    for (std::size_t package_index = 0;
         package_index < available_packages_.size();
         ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable || package.html_name.empty())
            continue;
        const auto existing = package_indexes_by_xml_id_.find(package.html_name);
        const bool real_id_exists =
            existing != package_indexes_by_xml_id_.end() &&
            std::any_of(existing->second.begin(), existing->second.end(),
                        [&](std::size_t index)
                        { return available_packages_[index].xml_id == package.html_name; });
        if (!real_id_exists)
            package_indexes_by_xml_id_[package.html_name].push_back(package_index);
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
    if (is_server_mail_reference(reference))
    {
        if (mta_.empty())
            return nullptr;

        std::vector<std::string> candidate_ids;
        const auto add_candidate = [&](std::string_view book_prefix)
        {
            if (book_prefix.empty())
                return;
            const std::string candidate =
                std::string(book_prefix) + ":" + mta_;
            if (std::find(
                    candidate_ids.begin(), candidate_ids.end(), candidate) ==
                candidate_ids.end())
                candidate_ids.push_back(candidate);
        };
        const std::size_t reference_separator = reference.find(':');
        if (reference_separator != std::string_view::npos)
        {
            add_candidate(reference.substr(0, reference_separator));
        }
        if (source)
        {
            const std::size_t source_separator = source->node_id.find(':');
            if (source_separator != std::string::npos)
            {
                add_candidate(
                    std::string_view(source->node_id).substr(0, source_separator));
            }
        }
        add_candidate("blfs");
        for (const std::string &candidate : candidate_ids)
        {
            const auto mapped = package_indexes_by_node_id_.find(candidate);
            if (mapped != package_indexes_by_node_id_.end())
                return &available_packages_[mapped->second];
        }
        return nullptr;
    }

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
    // Mirror the resolver's companion-book preference: GLFS for packages of
    // the GLFS book itself (handled above), otherwise BLFS.
    for (const std::size_t index : xml_matches->second)
    {
        if (available_packages_[index].book == core::BookSource::BLFS)
            return &available_packages_[index];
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
            follow_dependencies(current.dependencies.runtime_required);
            if (include_recommended_)
            {
                follow_dependencies(current.dependencies.recommended);
                follow_dependencies(current.dependencies.runtime_recommended);
            }
            if (include_optional_)
            {
                follow_dependencies(current.dependencies.optional);
                follow_dependencies(current.dependencies.runtime_optional);
            }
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

/// @brief Changes the virtual server-mail provider and refreshes dependency closure.
///
/// @param mta Provider package name, or empty when no provider is selected.
/// @return No value.
/// @throws None.
void PackageBrowserState::set_mta(std::string mta)
{
    mta_ = std::move(mta);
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

/// @brief Applies an explicit selection change to all eligible descendants of a folder.
///
/// The package list is rebuilt after the change so markers and dependency closure stay current.
///
/// @param book_index Index of the book tab containing the focused row.
/// @param selected Whether to select or deselect descendant packages.
/// @return Number of packages whose selection state changed.
/// @throws None.
std::size_t PackageBrowserState::set_folder_selected(
    std::size_t book_index,
    bool selected)
{
    if (book_index >= menu_entries.size() || !search_query.empty() ||
        show_selected_only)
        return 0;

    const int selected_index = selected_indexes[book_index];
    if (selected_index < 0 ||
        selected_index >= static_cast<int>(menu_entries[book_index].size()))
        return 0;

    const PackageMenuEntry &entry =
        menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    if (!entry.is_submenu || entry.submenu == nullptr)
        return 0;

    std::size_t modified_count = 0;
    std::vector<const PackageMenuNode *> pending = {entry.submenu};
    while (!pending.empty())
    {
        const PackageMenuNode *folder = pending.back();
        pending.pop_back();
        for (const std::size_t package_index : folder->package_indexes)
        {
            if (package_index >= available_packages_.size())
                continue;
            const core::PackageNode &package =
                available_packages_[package_index];
            if (!package.buildable || is_base_package(package))
                continue;

            if (selected)
                modified_count += selected_set.insert(package.node_id).second;
            else
                modified_count += selected_set.erase(package.node_id);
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
bool PackageBrowserState::jump_to_package(
    std::size_t book_index,
    std::size_t package_index)
{
    if (book_index >= navigation_stacks.size() ||
        package_index >= available_packages_.size())
        return false;

    const core::PackageNode &package = available_packages_[package_index];
    if (!package.buildable || package.book != kBookSources[book_index])
        return false;

    std::vector<const PackageMenuNode *> target_stack;
    const PackageMenuNode *folder = &package_trees[book_index];
    for (const std::string &title : package.menu_path)
    {
        const auto child = std::find_if(
            folder->children.begin(), folder->children.end(),
            [&title](const PackageMenuNode &candidate)
            {
                return candidate.title == title;
            });
        if (child == folder->children.end())
            return false;
        target_stack.push_back(&*child);
        folder = &*child;
    }
    if (std::find(
            folder->package_indexes.begin(),
            folder->package_indexes.end(),
            package_index) == folder->package_indexes.end())
        return false;

    search_query.clear();
    show_selected_only = false;
    saved_navigation_stacks_ = {};
    saved_selected_indexes_ = {};
    search_navigation_saved_ = false;
    navigation_stacks[book_index] = std::move(target_stack);
    rebuild_lists();

    const auto target_entry = std::find_if(
        menu_entries[book_index].begin(),
        menu_entries[book_index].end(),
        [package_index](const PackageMenuEntry &entry)
        {
            return !entry.is_back && !entry.is_submenu &&
                   entry.package_index == package_index;
        });
    if (target_entry == menu_entries[book_index].end())
        return false;
    selected_indexes[book_index] = static_cast<int>(
        std::distance(menu_entries[book_index].begin(), target_entry));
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

/// @brief Enumerates dependency paths from explicit selected roots to a package.
///
/// Required dependencies are always followed; recommended and optional links obey
/// the current browser settings. Cycles are excluded from each path.
///
/// @param target_node_id Fully qualified target ID or resolvable XML ID.
/// @param max_paths Maximum number of dependency chains to return.
/// @return Ordered paths from explicit roots to the target, capped at max_paths.
/// @throws None.
std::vector<std::vector<std::string>> PackageBrowserState::dependency_paths_to(
    std::string_view target_node_id,
    std::size_t max_paths) const
{
    std::vector<std::vector<std::string>> paths;
    if (max_paths == 0)
        return paths;

    const core::PackageNode *target =
        resolve_package_reference(target_node_id, nullptr);
    if (target == nullptr)
        return paths;

    std::vector<std::string> selected_roots(
        selected_set.begin(), selected_set.end());
    std::sort(selected_roots.begin(), selected_roots.end());
    std::unordered_set<std::string> unique_paths;

    for (const std::string &selected_root : selected_roots)
    {
        if (paths.size() >= max_paths)
            break;
        const core::PackageNode *root =
            resolve_package_reference(selected_root, nullptr);
        if (root == nullptr)
            continue;

        std::vector<std::string> current_path;
        std::unordered_set<std::size_t> on_path;
        const std::size_t root_index =
            package_indexes_by_node_id_.at(root->node_id);
        const auto visit = [&](const auto &self, std::size_t package_index) -> void
        {
            if (paths.size() >= max_paths)
                return;

            const core::PackageNode &current =
                available_packages_[package_index];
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
    std::array<std::size_t, 6> selected_counts = {};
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
