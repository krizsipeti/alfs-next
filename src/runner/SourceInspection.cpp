#include "alfs/runner/SourceInspection.hpp"

#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CargoVendor.hpp"
#include "alfs/core/DependencyScan.hpp"
#include "alfs/runner/ArchiveIO.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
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

/// @brief Reads the dependencies that the build files of an archive declare.
/// @param archive Source archive.
/// @param members Its members.
/// @param inspection Inspection whose top directory is set; its dependency files and
///        dependencies are filled.
/// @throws std::runtime_error If the archive cannot be read.
void read_declared_dependencies(const std::filesystem::path &archive,
                                const std::vector<ArchiveMemberInfo> &members,
                                SourceInspection &inspection)
{
    // Tree paths by depth, then name, so the top's files come first, with their member names.
    std::map<std::pair<std::size_t, std::string>, std::string> files;
    for (const ArchiveMemberInfo &member : members)
    {
        std::string path = tree_path(member.name, inspection.top_directory);
        if (member.type != 'f' || member.size > kInspectedFileLimit ||
            !core::is_dependency_file(path))
            continue;
        const auto depth = static_cast<std::size_t>(std::ranges::count(path, '/'));
        files.emplace(std::pair{depth, std::move(path)}, member.name);
    }
    std::set<std::string> wanted;
    for (const auto &[key, member_name] : files)
    {
        if (inspection.dependency_files.size() == core::kDependencyFileLimit)
            break;
        inspection.dependency_files.push_back(key.second);
        wanted.insert(member_name);
    }
    const std::map<std::string, std::string> contents = read_archive_members(archive, wanted);
    std::vector<core::DeclaredDependency> declared;
    for (const auto &[key, member_name] : files)
    {
        const auto content = contents.find(member_name);
        if (content == contents.end())
            continue;
        std::vector<core::DeclaredDependency> found =
            core::scan_build_file(key.second, content->second);
        declared.insert(declared.end(), std::make_move_iterator(found.begin()),
                        std::make_move_iterator(found.end()));
    }
    inspection.dependencies = core::merge_declared_dependencies(declared);
}
/// @brief Reads the crates of the top-level `Cargo.lock`.
/// @param inspection Inspection with its top files; its crates or crates error are set.
/// @param read_file Reads a top-level file of at most kInspectedFileLimit bytes.
/// @throws std::runtime_error If the archive cannot be read.
void read_cargo_lock(SourceInspection &inspection, const core::SourceFileReader &read_file)
{
    if (std::ranges::find(inspection.top_files, "Cargo.lock") == inspection.top_files.end())
    {
        inspection.crates_error = "the release has no Cargo.lock";
        return;
    }
    const std::optional<std::string> text = read_file("Cargo.lock");
    if (!text)
    {
        inspection.crates_error = "Cargo.lock is larger than the inspected file limit";
        return;
    }
    try
    {
        inspection.crates = core::parse_cargo_lock(*text);
    }
    catch (const std::runtime_error &error)
    {
        inspection.crates_error = error.what();
    }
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
    read_declared_dependencies(archive, members, inspection);
    read_cargo_lock(inspection, read_file);
    return inspection;
}

} // namespace alfs::runner
