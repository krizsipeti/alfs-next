#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageExporter.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <sys/stat.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Converts a tar member name or chroot path to an absolute rootfs key.
///
/// @param path Archive member path or in-chroot path.
/// @return Normalized absolute rootfs path, or empty for an unsafe traversal.
/// @throws None.
std::string normalize_archive_path(std::string_view path)
{
    if (path.empty())
        return {};
    std::filesystem::path normalized(path);
    if (normalized.is_absolute())
        normalized = normalized.relative_path();
    normalized = normalized.lexically_normal();
    if (normalized == ".")
        return "/";
    for (const std::filesystem::path &component : normalized)
    {
        if (component == "..")
            return {};
    }
    std::string normalized_string = normalized.generic_string();
    while (!normalized_string.empty() && normalized_string.back() == '/')
        normalized_string.pop_back();
    if (normalized_string.empty() || normalized_string == ".")
        return "/";
    return "/" + normalized_string;
}

/// @brief Identifies ownership map paths that must not enter the rootfs artifact.
///
/// @param path Normalized absolute in-chroot path.
/// @return True for source and temporary trees.
/// @throws None.
bool is_excluded_ownership_path(std::string_view path)
{
    return path == "/sources" || path.starts_with("/sources/") || path == "/tmp" ||
           path.starts_with("/tmp/");
}

/// @brief Parses an unsigned decimal account ID without accepting trailing text.
///
/// @param text Decimal ID field.
/// @param value Destination for the parsed ID.
/// @return True when the complete field is a valid unsigned integer.
/// @throws None.
bool parse_decimal_id(std::string_view text, std::uint64_t &value)
{
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

/// @brief Loads the last valid UID/GID entry for each existing rootfs path.
///
/// @param ownership_log TSV file emitted by the sandbox ownership shim.
/// @param rootfs Target root filesystem used to filter stale entries.
/// @return Ownership entries keyed by normalized in-chroot path.
/// @throws std::runtime_error If a map row is malformed or cannot be read.
std::map<std::string, ArchiveOwnership>
load_ownership_map(const std::filesystem::path &ownership_log, const std::filesystem::path &rootfs)
{
    std::map<std::string, ArchiveOwnership> ownership;
    std::error_code status_error;
    const std::filesystem::file_status log_status =
        std::filesystem::symlink_status(ownership_log, status_error);
    if (status_error == std::errc::no_such_file_or_directory ||
        log_status.type() == std::filesystem::file_type::not_found)
        return ownership;
    if (status_error)
        throw std::runtime_error("Unable to inspect ownership map " + ownership_log.string() +
                                 ": " + status_error.message());
    if (!std::filesystem::is_regular_file(log_status))
        throw std::runtime_error("Ownership map is not a regular file: " + ownership_log.string());

    std::ifstream input(ownership_log);
    if (!input)
        throw std::runtime_error("Unable to read ownership map " + ownership_log.string());
    const std::filesystem::path canonical_rootfs = std::filesystem::weakly_canonical(rootfs);
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line))
    {
        ++line_number;
        const std::size_t uid_separator = line.find('\t');
        const std::size_t gid_separator = uid_separator == std::string::npos
                                              ? std::string::npos
                                              : line.find('\t', uid_separator + 1);
        if (uid_separator == std::string::npos || gid_separator == std::string::npos ||
            line.find('\t', gid_separator + 1) != std::string::npos)
            throw std::runtime_error("Malformed ownership map row " + std::to_string(line_number) +
                                     ".");

        ArchiveOwnership entry;
        if (!parse_decimal_id(
                std::string_view(line).substr(uid_separator + 1, gid_separator - uid_separator - 1),
                entry.uid) ||
            !parse_decimal_id(std::string_view(line).substr(gid_separator + 1), entry.gid))
            throw std::runtime_error("Invalid numeric ID in ownership map row " +
                                     std::to_string(line_number) + ".");

        const std::string path =
            normalize_archive_path(std::string_view(line).substr(0, uid_separator));
        if (path.empty() || is_excluded_ownership_path(path))
            continue;
        const std::filesystem::path relative_path = std::filesystem::path(path).relative_path();
        const std::filesystem::path target = rootfs / relative_path;
        std::error_code target_error;
        const std::filesystem::file_status target_status =
            std::filesystem::symlink_status(target, target_error);
        if (target_error == std::errc::no_such_file_or_directory ||
            target_status.type() == std::filesystem::file_type::not_found)
            continue;
        if (target_error)
            throw std::runtime_error("Unable to inspect ownership target " + target.string() +
                                     ": " + target_error.message());
        if (!std::filesystem::exists(target_status) && !std::filesystem::is_symlink(target_status))
            continue;

        std::error_code parent_error;
        const std::filesystem::path canonical_parent =
            std::filesystem::weakly_canonical(target.parent_path(), parent_error);
        if (parent_error)
            continue;
        const std::filesystem::path relative_parent =
            canonical_parent.lexically_relative(canonical_rootfs);
        if (relative_parent.empty() || *relative_parent.begin() == "..")
            continue;
        ownership.insert_or_assign(path, entry);
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading ownership map " + ownership_log.string());
    return ownership;
}
} // namespace

namespace detail
{
std::map<std::string, ArchiveOwnership>
load_rootfs_ownership(const std::filesystem::path &ownership_log,
                      const std::filesystem::path &rootfs)
{
    return load_ownership_map(ownership_log, rootfs);
}

/// @brief Packages rootfs and rewrites archive owners from the rootless ownership map.
///
/// @param plan Build metadata embedded in the resulting archive.
/// @param rootfs Target root filesystem to package.
/// @param output_file Destination compressed tar archive.
/// @param ownership_log TSV map emitted by root-context sandbox commands.
/// @return None.
/// @throws std::runtime_error If tar creation, ownership rewriting, or compression fails.
void export_rootfs(const core::BuildPlan &plan, const std::filesystem::path &rootfs,
                   const std::filesystem::path &output_file,
                   const std::filesystem::path &ownership_log)
{
    namespace fs = std::filesystem;
    fs::create_directories(output_file.parent_path());
    const fs::path canonical_rootfs = fs::weakly_canonical(rootfs);
    const fs::path canonical_output = fs::weakly_canonical(output_file);
    const fs::path relative_output = canonical_output.lexically_relative(canonical_rootfs);
    if (relative_output.empty() || *relative_output.begin() != "..")
        throw std::runtime_error("Artifact output must be outside the target root filesystem.");

    const std::map<std::string, ArchiveOwnership> ownership =
        load_ownership_map(ownership_log, rootfs);
    const ArchiveAccountNames account_names = load_archive_account_names(rootfs);

    const fs::path staging_dir =
        output_file.parent_path() /
        (".alfs-output-" + std::to_string(static_cast<long long>(getpid())));
    if (fs::exists(staging_dir))
        throw std::runtime_error("Temporary output path already exists: " + staging_dir.string());
    if (mkdir(staging_dir.c_str(), S_IRWXU) != 0)
        throw std::runtime_error("Unable to create temporary output directory: " +
                                 std::string(std::strerror(errno)));
    const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
    const nlohmann::json metadata = {{"schema_version", plan.schema_version},
                                     {"distribution", plan.distro_name},
                                     {"profile", plan.profile},
                                     {"target_arch", plan.target_arch},
                                     {"book_revisions", plan.book_revisions}};
    std::ofstream metadata_file(metadata_path);
    if (!metadata_file)
    {
        fs::remove_all(staging_dir);
        throw std::runtime_error("Unable to create build metadata for the artifact.");
    }
    metadata_file << metadata.dump(2) << '\n';
    metadata_file.close();
    if (!metadata_file)
    {
        fs::remove_all(staging_dir);
        throw std::runtime_error("Failed while writing build metadata for the artifact.");
    }

    const fs::path temporary_file = staging_dir / "rootfs.tar.zst";
    try
    {
        // Owners come from the rootless ownership map (0:0 otherwise),
        // names from the target's own passwd and group files.
        const auto owner_of = [&](const std::string &path)
        {
            ArchiveEntryOwner owner;
            if (const auto recorded = ownership.find(path); recorded != ownership.end())
            {
                owner.uid = recorded->second.uid;
                owner.gid = recorded->second.gid;
            }
            if (const auto user = account_names.users.find(owner.uid);
                user != account_names.users.end())
                owner.uname = user->second;
            if (const auto group = account_names.groups.find(owner.gid);
                group != account_names.groups.end())
                owner.gname = group->second;
            return owner;
        };
        const auto excluded = [](const std::string &path)
        {
            return path == "/sources" || path == "/var/lib/alfs/lock" ||
                   path == "/var/lib/alfs/overlay";
        };
        TarWriter writer(temporary_file, ArchiveCompression::Zstd);
        writer.add_tree(rootfs, ".", excluded, owner_of);
        writer.add_path(metadata_path, "ALFS-BUILD.json", ArchiveEntryOwner{});
        writer.close();
    }
    catch (...)
    {
        std::error_code cleanup_error;
        fs::remove_all(staging_dir, cleanup_error);
        throw;
    }
    if (!fs::is_regular_file(temporary_file) || fs::file_size(temporary_file) == 0)
    {
        std::error_code ec;
        fs::remove_all(staging_dir, ec);
        throw std::runtime_error("Root filesystem archive was not created correctly.");
    }
    std::error_code ec;
    fs::rename(temporary_file, output_file, ec);
    if (ec)
    {
        std::error_code cleanup_error;
        fs::remove_all(staging_dir, cleanup_error);
        throw std::runtime_error("Unable to move completed archive into place: " + ec.message());
    }
    fs::remove_all(staging_dir, ec);
    if (ec)
        throw std::runtime_error("Archive was created, but temporary output cleanup failed: " +
                                 ec.message());
}
} // namespace detail

} // namespace alfs::runner
