#include "alfs/runner/SourceInspection.hpp"

#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/runner/ArchiveIO.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{

namespace
{
/// @brief Returns a member's path inside the source tree.
/// @param name Member name as listed (`./pkg-1.0/meson.build`).
/// @param top_directory The archive's single top directory, or empty.
/// @return The path below the top directory (`meson.build`); empty for the top directory
///         itself and for members outside it.
/// @throws std::bad_alloc If memory runs out.
std::string tree_path(std::string_view name, const std::string &top_directory)
{
    while (name.starts_with("./"))
        name.remove_prefix(2);
    if (!top_directory.empty())
    {
        if (!name.starts_with(top_directory) || name.size() <= top_directory.size() ||
            name[top_directory.size()] != '/')
            return {};
        name.remove_prefix(top_directory.size() + 1);
    }
    return std::string(name);
}
} // namespace

SourceInspection inspect_source_archive(const std::filesystem::path &archive)
{
    const std::vector<ArchiveMemberInfo> members = list_archive(archive);
    SourceInspection inspection;
    inspection.top_directory = single_top_directory(members).value_or(std::string());
    // Regular top-level files by their name in the tree, with the member that holds them.
    std::map<std::string, const ArchiveMemberInfo *> top_files;
    for (const ArchiveMemberInfo &member : members)
    {
        const std::string path = tree_path(member.name, inspection.top_directory);
        if (member.type == 'f' && !path.empty() && path.find('/') == std::string::npos)
            top_files.emplace(path, &member);
    }
    for (const auto &[name, member] : top_files)
        inspection.top_files.push_back(name);
    const core::SourceFileReader read_file =
        [&archive, &top_files](std::string_view name) -> std::optional<std::string>
    {
        const auto found = top_files.find(std::string(name));
        if (found == top_files.end() || found->second->size > kInspectedFileLimit)
            return std::nullopt;
        return read_archive_member(archive, found->second->name);
    };
    inspection.build = core::guess_build_system(inspection.top_files, read_file);
    return inspection;
}

} // namespace alfs::runner
