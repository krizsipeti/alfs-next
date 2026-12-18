#include "alfs/tui/PackageBrowserState.hpp"

#include "alfs/core/BookSource.hpp"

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
/// @brief Tab names of #kCompanionBooks.
constexpr std::array<std::string_view, kBookTabCount - 1> kCompanionBookNames = {"BLFS", "GLFS",
                                                                                 "SLFS", "CUSTOM"};

/// @brief Identifies a virtual server-mail dependency reference.
///
/// @param reference Fully qualified or unqualified book reference.
/// @return True when the reference names server-mail.
/// @throws None.
bool is_server_mail_reference(std::string_view reference)
{
    return reference == "server-mail" || reference == "blfs:server-mail" ||
           reference == "glfs:server-mail" || reference == "slfs:server-mail";
}

/// @brief Builds the selection ID of one grouped-package member.
/// @param group_id Node ID of the grouped package.
/// @param member_name Version-less member name.
/// @return `<group_id>/<member_name>`.
/// @throws None.
std::string member_id(const std::string &group_id, const std::string &member_name)
{
    return group_id + core::kGroupMemberSeparator + member_name;
}

const std::vector<core::GroupMember> kNoMembers;
} // namespace

namespace detail
{
std::string selection_package_id(std::string_view selection)
{
    const std::size_t book = selection.find(':');
    const std::size_t member =
        selection.find(core::kGroupMemberSeparator, book == std::string_view::npos ? 0 : book + 1);
    return std::string(selection.substr(0, member));
}
} // namespace detail

using namespace detail;

/// @brief Converts each supported profile spelling to its independent selections.
///
/// @param profile Profile ID from the configuration.
/// @return Base system and add-on focus pair.
/// @throws std::runtime_error If the profile ID is unsupported.
ProfileComponents decompose_profile(std::string_view profile)
{
    if (profile == "lfs")
        return {.base_system = "lfs", .book_focus = "base"};
    if (profile == "mlfs")
        return {.base_system = "mlfs", .book_focus = "base"};
    if (profile == "glfs")
        return {.base_system = "mlfs", .book_focus = "glfs"};
    if (profile == "blfs-lfs")
        return {.base_system = "lfs", .book_focus = "blfs"};
    if (profile == "blfs-mlfs")
        return {.base_system = "mlfs", .book_focus = "blfs"};
    if (profile == "slfs-lfs")
        return {.base_system = "lfs", .book_focus = "slfs"};
    if (profile == "slfs-mlfs")
        return {.base_system = "mlfs", .book_focus = "slfs"};
    throw std::runtime_error("Unsupported profile '" + std::string(profile) + "'.");
}

/// @brief Converts base-system and book-focus selections to a supported profile ID.
///
/// @param base_system Base system ID selected by the user.
/// @param book_focus Book focus selected by the user.
/// @return Supported profile ID, always using MLFS for GLFS.
/// @throws std::runtime_error If either selection is unsupported.
std::string compose_profile(std::string_view base_system, std::string_view book_focus)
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
PackageBrowserState::PackageBrowserState(const std::vector<core::PackageNode> &available_packages,
                                         const std::vector<std::string> &selected_packages,
                                         bool include_recommended, bool include_optional,
                                         std::string mta)
    : available_packages_(available_packages)
    , include_recommended_(include_recommended)
    , include_optional_(include_optional)
    , mta_(std::move(mta))
    , base_book_(std::ranges::any_of(available_packages, [](const core::PackageNode &package)
                                     { return package.book == core::BookSource::MLFS; })
                     ? core::BookSource::MLFS
                     : core::BookSource::LFS)
{
    for (const std::string &selected : selected_packages)
    {
        if (!selected.starts_with("lfs:") && !selected.starts_with("mlfs:"))
            selected_set.insert(selected);
    }
    index_packages();
    rebuild_lists();
}

void PackageBrowserState::index_packages()
{
    for (std::size_t package_index = 0; package_index < available_packages_.size(); ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable)
            continue;
        package_indexes_by_node_id_.emplace(package.node_id, package_index);
        package_indexes_by_xml_id_[package.xml_id].push_back(package_index);
    }
    // Rendered page names (x7lib.html -> xorg7-lib) are what external ulink
    // references use; register them unless a real section id already exists.
    for (std::size_t package_index = 0; package_index < available_packages_.size(); ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable || package.html_name.empty())
            continue;
        const auto existing = package_indexes_by_xml_id_.find(package.html_name);
        const bool real_id_exists =
            existing != package_indexes_by_xml_id_.end() &&
            std::any_of(existing->second.begin(), existing->second.end(), [&](std::size_t index)
                        { return available_packages_[index].xml_id == package.html_name; });
        if (!real_id_exists)
            package_indexes_by_xml_id_[package.html_name].push_back(package_index);
    }
    for (std::size_t package_index = 0; package_index < available_packages_.size(); ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable)
            continue;
        std::vector<core::GroupMember> members = core::group_members(package);
        if (members.empty())
            continue;
        PackageMenuNode node;
        node.title = package_title(package);
        node.group_package_index = package_index;
        group_nodes_.emplace(package_index, std::move(node));
        group_members_.emplace(package_index, std::move(members));
    }
    for (std::size_t book_index = 0; book_index < kBookTabCount; ++book_index)
        build_book_tree(book_index);
}

void PackageBrowserState::reload_packages(core::BookSource base_book)
{
    base_book_ = base_book;
    package_indexes_by_node_id_.clear();
    package_indexes_by_xml_id_.clear();
    group_nodes_.clear();
    group_members_.clear();
    required_by.clear();
    implied_set.clear();
    for (std::size_t book_index = 0; book_index < kBookTabCount; ++book_index)
    {
        navigation_stacks.at(book_index).clear();
        saved_navigation_stacks_.at(book_index).clear();
        selected_indexes.at(book_index) = 0;
        saved_selected_indexes_.at(book_index) = 0;
    }
    search_navigation_saved_ = false;
    index_packages();
    rebuild_lists();
}

core::BookSource PackageBrowserState::book_source(std::size_t book_index) const
{
    if (book_index == 0)
        return base_book_;
    if (book_index < kBookTabCount)
        return kCompanionBooks.at(book_index - 1);
    return core::BookSource::Custom;
}

std::string PackageBrowserState::book_name(std::size_t book_index) const
{
    if (book_index == 0)
        return base_book_ == core::BookSource::MLFS ? "MLFS" : "LFS";
    if (book_index < kBookTabCount)
        return std::string(kCompanionBookNames.at(book_index - 1));
    return "UNKNOWN";
}

void PackageBrowserState::build_book_tree(std::size_t book_index)
{
    package_trees[book_index] = {};
    for (std::size_t package_index = 0; package_index < available_packages_.size(); ++package_index)
    {
        const core::PackageNode &package = available_packages_[package_index];
        if (!package.buildable || package.book != book_source(book_index))
            continue;
        PackageMenuNode *folder = &package_trees[book_index];
        for (const std::string &title : package.menu_path)
        {
            auto child =
                std::ranges::find_if(folder->children, [&title](const PackageMenuNode &candidate)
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

const core::PackageNode *
PackageBrowserState::resolve_package_reference(std::string_view reference,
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
            const std::string candidate = std::string(book_prefix) + ":" + mta_;
            if (std::ranges::find(candidate_ids, candidate) == candidate_ids.end())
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
                add_candidate(std::string_view(source->node_id).substr(0, source_separator));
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

    const auto node_match = package_indexes_by_node_id_.find(std::string(reference));
    if (node_match != package_indexes_by_node_id_.end())
        return &available_packages_[node_match->second];
    if (reference.find(':') != std::string_view::npos)
        return nullptr;

    const auto xml_matches = package_indexes_by_xml_id_.find(std::string(reference));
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
        if (candidate.book == core::BookSource::LFS || candidate.book == core::BookSource::MLFS)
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
            resolve_package_reference(selection_package_id(selected_id), nullptr);
        if (root == nullptr)
            continue;
        const std::size_t root_index = package_indexes_by_node_id_.at(root->node_id);
        std::vector<std::size_t> pending = {root_index};
        std::unordered_set<std::size_t> visited = {root_index};
        while (!pending.empty())
        {
            const std::size_t current_index = pending.back();
            pending.pop_back();
            const core::PackageNode &current = available_packages_[current_index];
            auto follow_dependencies = [&](const std::vector<std::string> &references)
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
    else if (!search_query.empty() && query.empty() && search_navigation_saved_)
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
    // Grouped packages: a full or partial selection is cleared, otherwise the
    // whole group is selected.
    if (package_selection(package) != SelectionState::None)
    {
        clear_group_selection(package);
        rebuild_lists();
        return true;
    }
    selected_set.insert(package.node_id);
    rebuild_lists();
    return true;
}

std::size_t PackageBrowserState::clear_group_selection(const core::PackageNode &group)
{
    std::size_t removed = selected_set.erase(group.node_id);
    const auto members = package_indexes_by_node_id_.find(group.node_id);
    if (members != package_indexes_by_node_id_.end())
    {
        for (const core::GroupMember &member : members_of(members->second))
            removed += selected_set.erase(member_id(group.node_id, member.name));
    }
    return removed;
}

void PackageBrowserState::select_members_except(const core::PackageNode &group,
                                                const std::string &excluded)
{
    const auto index = package_indexes_by_node_id_.find(group.node_id);
    if (index == package_indexes_by_node_id_.end())
        return;
    for (const core::GroupMember &member : members_of(index->second))
    {
        if (member.name != excluded)
            selected_set.insert(member_id(group.node_id, member.name));
    }
}

bool PackageBrowserState::toggle_member(const core::PackageNode &group, std::size_t member_index)
{
    if (is_base_package(group))
        return false;
    const auto index = package_indexes_by_node_id_.find(group.node_id);
    if (index == package_indexes_by_node_id_.end())
        return false;
    const std::vector<core::GroupMember> &members = members_of(index->second);
    if (member_index >= members.size())
        return false;
    const core::GroupMember &member = members[member_index];
    const std::string id = member_id(group.node_id, member.name);
    if (selected_set.erase(group.node_id) > 0)
    {
        select_members_except(group, member.name);
    }
    else if (selected_set.erase(id) == 0)
    {
        selected_set.insert(id);
        const bool all_selected = std::ranges::all_of(
            members, [&](const core::GroupMember &candidate)
            { return selected_set.contains(member_id(group.node_id, candidate.name)); });
        if (all_selected)
        {
            clear_group_selection(group);
            selected_set.insert(group.node_id);
        }
    }
    rebuild_lists();
    return true;
}

const std::vector<core::GroupMember> &
PackageBrowserState::members_of(std::size_t package_index) const
{
    const auto members = group_members_.find(package_index);
    return members == group_members_.end() ? kNoMembers : members->second;
}

SelectionState PackageBrowserState::package_selection(const core::PackageNode &package) const
{
    if (selected_set.contains(package.node_id))
        return SelectionState::Full;
    const auto index = package_indexes_by_node_id_.find(package.node_id);
    if (index == package_indexes_by_node_id_.end())
        return SelectionState::None;
    const std::vector<core::GroupMember> &members = members_of(index->second);
    std::size_t selected = 0;
    for (const core::GroupMember &member : members)
        selected += selected_set.contains(member_id(package.node_id, member.name)) ? 1 : 0;
    if (selected == 0)
        return SelectionState::None;
    return selected == members.size() ? SelectionState::Full : SelectionState::Partial;
}

bool PackageBrowserState::is_member_selected(const core::PackageNode &group,
                                             const core::GroupMember &member) const
{
    return selected_set.contains(group.node_id) ||
           selected_set.contains(member_id(group.node_id, member.name));
}

std::pair<std::pair<std::size_t, std::size_t>, SelectionState>
PackageBrowserState::folder_selection(const PackageMenuNode *folder) const
{
    std::size_t selected = 0;
    std::size_t total = 0;
    bool partial = false;
    if (folder != nullptr && folder->is_group())
    {
        const core::PackageNode &group = available_packages_[folder->group_package_index];
        for (const core::GroupMember &member : members_of(folder->group_package_index))
        {
            ++total;
            selected += is_member_selected(group, member) ? 1 : 0;
        }
    }
    else
    {
        std::vector<const PackageMenuNode *> pending = {folder};
        while (!pending.empty())
        {
            const PackageMenuNode *current = pending.back();
            pending.pop_back();
            if (current == nullptr)
                continue;
            for (const std::size_t package_index : current->package_indexes)
            {
                const core::PackageNode &package = available_packages_[package_index];
                if (!package.buildable || is_base_package(package))
                    continue;
                ++total;
                const SelectionState state = package_selection(package);
                selected += state != SelectionState::None ? 1 : 0;
                partial = partial || state == SelectionState::Partial;
            }
            for (const PackageMenuNode &child : current->children)
                pending.push_back(&child);
        }
    }
    SelectionState state = SelectionState::None;
    if (selected > 0)
        state = selected == total && !partial ? SelectionState::Full : SelectionState::Partial;
    return {{selected, total}, state};
}

std::string PackageBrowserState::folder_label(const PackageMenuNode &folder) const
{
    const auto [counts, state] = folder_selection(&folder);
    std::string marker = state == SelectionState::Full      ? "[*] "
                         : state == SelectionState::Partial ? "[~] "
                                                            : "[+] ";
    if (folder.is_group() && state == SelectionState::None &&
        implied_set.contains(available_packages_[folder.group_package_index].node_id))
        marker = "[+] ";
    std::string label = marker + folder.title;
    if (folder.is_group() || counts.first > 0)
        label += "  (" + std::to_string(counts.first) + "/" + std::to_string(counts.second) + ")";
    return label;
}

bool PackageBrowserState::is_base_package(const core::PackageNode &package) const
{
    return package.book == core::BookSource::LFS || package.book == core::BookSource::MLFS;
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
        if (!package.buildable)
            continue;
        if (is_base_package(package) || implied_set.contains(package.node_id))
        {
            total += package.estimated_sbu;
            continue;
        }
        const SelectionState state = package_selection(package);
        if (state == SelectionState::Full)
            total += package.estimated_sbu;
        else if (state == SelectionState::Partial)
        {
            // A partially selected group builds only its chosen members.
            const auto [counts, ignored] =
                folder_selection(&group_nodes_.at(package_indexes_by_node_id_.at(package.node_id)));
            (void)ignored;
            total += package.estimated_sbu * static_cast<double>(counts.first) /
                     static_cast<double>(std::max<std::size_t>(1, counts.second));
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
        if (!package.buildable)
            continue;
        if (is_base_package(package) || implied_set.contains(package.node_id))
        {
            total += package.estimated_disk_mb;
            continue;
        }
        const SelectionState state = package_selection(package);
        if (state == SelectionState::Full)
            total += package.estimated_disk_mb;
        else if (state == SelectionState::Partial)
        {
            // A partially selected group builds only its chosen members.
            const auto [counts, ignored] =
                folder_selection(&group_nodes_.at(package_indexes_by_node_id_.at(package.node_id)));
            (void)ignored;
            total += package.estimated_disk_mb * static_cast<double>(counts.first) /
                     static_cast<double>(std::max<std::size_t>(1, counts.second));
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

std::string PackageBrowserState::package_title(const core::PackageNode &package)
{
    return package.name.empty() ? package.xml_id : package.name;
}

std::string PackageBrowserState::package_path(const core::PackageNode &package)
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

std::string PackageBrowserState::package_marker(const core::PackageNode &package) const
{
    if (is_base_package(package))
        return "[BASE] ";
    if (implied_set.contains(package.node_id))
        return "[DEP] ";
    switch (package_selection(package))
    {
    case SelectionState::Full:
        return "[X] ";
    case SelectionState::Partial:
        return "[~] ";
    case SelectionState::None:
        break;
    }
    return "[ ] ";
}

} // namespace alfs::tui
