#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/core/Version.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/OwnershipMap.hpp"
#include "alfs/runner/PackageExporter.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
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

/// @brief Resolves a rootfs-relative path the way the chroot sees it.
///
/// @details Symlinks are followed inside @p rootfs: an absolute target starts
/// again at the rootfs root and `..` stops there, so a link such as
/// `lib64 -> /usr/lib` is never resolved against the host.
///
/// @param rootfs Target root filesystem.
/// @param relative Path relative to the rootfs root.
/// @return The resolved rootfs-relative path, or nothing when a component is
///         missing, not a directory, or the links loop.
/// @throws std::runtime_error If a component cannot be inspected for another reason.
std::optional<std::filesystem::path> resolve_in_rootfs(const std::filesystem::path &rootfs,
                                                       const std::filesystem::path &relative)
{
    constexpr int kMaxLinks = 40;
    std::vector<std::string> resolved;
    std::deque<std::string> pending;
    for (const std::filesystem::path &component : relative)
        pending.push_back(component.string());
    int links = 0;
    while (!pending.empty())
    {
        const std::string component = std::move(pending.front());
        pending.pop_front();
        if (component.empty() || component == "." || component == "/")
            continue;
        if (component == "..")
        {
            if (!resolved.empty())
                resolved.pop_back();
            continue;
        }
        std::filesystem::path candidate = rootfs;
        for (const std::string &part : resolved)
            candidate /= part;
        candidate /= component;
        struct stat status{};
        if (::lstat(candidate.c_str(), &status) != 0)
        {
            if (errno == ENOENT || errno == ENOTDIR)
                return std::nullopt;
            throw std::runtime_error("Unable to inspect ownership target " + candidate.string() +
                                     ": " + core::errno_text(errno));
        }
        if (!S_ISLNK(status.st_mode))
        {
            resolved.push_back(component);
            continue;
        }
        if (++links > kMaxLinks)
            return std::nullopt;
        std::error_code error;
        const std::filesystem::path target = std::filesystem::read_symlink(candidate, error);
        if (error)
            throw std::runtime_error("Unable to read link " + candidate.string() + ": " +
                                     error.message());
        if (target.is_absolute())
            resolved.clear();
        std::vector<std::string> target_components;
        for (const std::filesystem::path &part : target.relative_path())
            target_components.push_back(part.string());
        pending.insert(pending.begin(), target_components.begin(), target_components.end());
    }
    std::filesystem::path result;
    for (const std::string &part : resolved)
        result /= part;
    return result;
}

/// @brief Creates the private staging directory of an export next to its output.
///
/// @param output_file Destination archive; the directory is created beside it.
/// @return Path of the new directory (`.alfs-output-XXXXXX`).
/// @throws std::runtime_error If the directory cannot be created.
std::filesystem::path create_staging_directory(const std::filesystem::path &output_file)
{
    // A unique private directory: a stale one left by an earlier run with the
    // same PID (common in containers) no longer blocks the export.
    std::string staging_template = (output_file.parent_path() / ".alfs-output-XXXXXX").string();
    if (::mkdtemp(staging_template.data()) == nullptr)
        throw std::runtime_error("Unable to create temporary output directory: " +
                                 core::errno_text(errno));
    return staging_template;
}

/// @brief Writes the archive's `ALFS-BUILD.json` into the staging directory.
///
/// @param plan Build plan whose schema, distribution, profile, architecture, and book
///        revisions are recorded, with the tool version.
/// @param staging_dir Private staging directory; removed when the file cannot be written.
/// @return Path of the written metadata file.
/// @throws std::runtime_error If the file cannot be created or written.
std::filesystem::path write_build_metadata(const core::BuildPlan &plan,
                                           const std::filesystem::path &staging_dir)
{
    namespace fs = std::filesystem;
    const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
    const nlohmann::json metadata = {{"schema_version", plan.schema_version},
                                     {"tool_version", std::string(core::tool_version())},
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
    // Not dump() inline: see core::json_text.
    metadata_file << core::json_text(metadata, 2) << '\n';
    metadata_file.close();
    if (!metadata_file)
    {
        fs::remove_all(staging_dir);
        throw std::runtime_error("Failed while writing build metadata for the artifact.");
    }
    return metadata_path;
}

/// @brief Writes the rootfs and its metadata file into a zstd-compressed tar archive.
///
/// @details `/sources`, the lock file of older versions, and the overlay
/// layers are left out.
///
/// @param rootfs Target root filesystem to package.
/// @param temporary_file Archive to write, in the staging directory.
/// @param metadata_path `ALFS-BUILD.json` added at the top of the archive.
/// @param ownership Owners recorded by the rootless ownership map, by in-root path.
/// @param account_names User and group names from the target's passwd and group files.
/// @throws std::runtime_error If the archive cannot be written.
void write_rootfs_archive(const std::filesystem::path &rootfs,
                          const std::filesystem::path &temporary_file,
                          const std::filesystem::path &metadata_path,
                          const std::map<std::string, ArchiveOwnership> &ownership,
                          const ArchiveAccountNames &account_names)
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

/// @brief Moves a finished archive to its destination and removes the staging directory.
///
/// @param staging_dir Private staging directory; also removed when the archive is refused or
///        cannot be moved.
/// @param temporary_file Finished archive in the staging directory.
/// @param output_file Destination archive.
/// @throws std::runtime_error If the archive is missing or empty, cannot be renamed, or the
///         staging directory cannot be removed afterwards.
void move_archive_into_place(const std::filesystem::path &staging_dir,
                             const std::filesystem::path &temporary_file,
                             const std::filesystem::path &output_file)
{
    namespace fs = std::filesystem;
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

/// @brief Parses the rows of an ownership map (the last row of a path wins).
///
/// @param text Map contents: `<path>\t<uid>\t<gid>` rows.
/// @param source Where the text came from, for messages.
/// @return Owners keyed by normalized absolute in-chroot path; rows with `..` are dropped.
/// @throws std::runtime_error If a row is not three fields, or an ID is not a whole decimal
///         number within the uid_t/gid_t range.
std::map<std::string, ArchiveOwnership> parse_ownership_text(std::string_view text,
                                                             const std::string &source)
{
    std::map<std::string, ArchiveOwnership> ownership;
    std::size_t line_number = 0;
    std::size_t line_start = 0;
    while (line_start < text.size())
    {
        std::size_t line_end = text.find('\n', line_start);
        if (line_end == std::string_view::npos)
            line_end = text.size();
        const std::string_view line = text.substr(line_start, line_end - line_start);
        line_start = line_end + 1;
        ++line_number;
        if (line.empty())
            continue;
        const std::size_t uid_separator = line.find('\t');
        const std::size_t gid_separator = uid_separator == std::string_view::npos
                                              ? std::string_view::npos
                                              : line.find('\t', uid_separator + 1);
        if (uid_separator == std::string_view::npos || gid_separator == std::string_view::npos ||
            line.find('\t', gid_separator + 1) != std::string_view::npos)
            throw std::runtime_error("Malformed ownership map row " + std::to_string(line_number) +
                                     " in " + source + ".");

        ArchiveOwnership entry;
        if (!parse_decimal_id(line.substr(uid_separator + 1, gid_separator - uid_separator - 1),
                              entry.uid) ||
            !parse_decimal_id(line.substr(gid_separator + 1), entry.gid) ||
            entry.uid > 0xFFFFFFFEU || entry.gid > 0xFFFFFFFEU)
            throw std::runtime_error("Invalid numeric ID in ownership map row " +
                                     std::to_string(line_number) + " in " + source + ".");

        const std::string path = normalize_archive_path(line.substr(0, uid_separator));
        if (path.empty())
            continue;
        ownership.insert_or_assign(path, entry);
    }
    return ownership;
}

/// @brief Reads the map that a build made before the map moved into the rootfs left in its
/// logs directory.
///
/// @param ownership_log `<logs>/ownership-map.tsv`; a missing file gives no rows.
/// @return Owners keyed by normalized absolute in-chroot path.
/// @throws std::runtime_error If something other than a regular file is there, it cannot be
///         read, or a row is malformed.
std::map<std::string, ArchiveOwnership>
read_legacy_ownership_map(const std::filesystem::path &ownership_log)
{
    std::error_code status_error;
    const std::filesystem::file_status log_status =
        std::filesystem::symlink_status(ownership_log, status_error);
    if (status_error == std::errc::no_such_file_or_directory ||
        log_status.type() == std::filesystem::file_type::not_found)
        return {};
    if (status_error)
        throw std::runtime_error("Unable to inspect ownership map " + ownership_log.string() +
                                 ": " + status_error.message());
    if (!std::filesystem::is_regular_file(log_status))
        throw std::runtime_error("Ownership map is not a regular file: " + ownership_log.string());
    const std::optional<std::string> text = core::read_regular_file(ownership_log);
    if (!text)
        return {};
    return parse_ownership_text(*text, ownership_log.string());
}

} // namespace

namespace detail
{
std::map<std::string, ArchiveOwnership> recorded_ownership(const std::filesystem::path &rootfs,
                                                           const std::filesystem::path &log_dir)
{
    if (const std::optional<std::string> text = read_ownership_map(rootfs))
        return parse_ownership_text(*text, (rootfs / kOwnershipMapPath).string());
    require_ownership_logs(log_dir, rootfs);
    if (log_dir.empty())
        return {};
    return read_legacy_ownership_map(log_dir / kLegacyOwnershipMapName);
}

std::map<std::string, ArchiveOwnership> rootfs_ownership(const std::filesystem::path &rootfs,
                                                         const std::filesystem::path &log_dir)
{
    std::map<std::string, ArchiveOwnership> ownership;
    for (const auto &[path, entry] : recorded_ownership(rootfs, log_dir))
    {
        if (is_excluded_ownership_path(path))
            continue;
        const std::filesystem::path in_root(path);
        // The parent is resolved as the chroot sees it; the entry is kept under
        // that real path, which is the one a walk of the rootfs reaches.
        const std::optional<std::filesystem::path> parent =
            resolve_in_rootfs(rootfs, in_root.parent_path().relative_path());
        if (!parent)
            continue;
        const std::filesystem::path relative =
            path == "/" ? std::filesystem::path() : *parent / in_root.filename();
        struct stat status{};
        if (::lstat((rootfs / relative).c_str(), &status) != 0)
        {
            if (errno == ENOENT || errno == ENOTDIR)
                continue;
            throw std::runtime_error("Unable to inspect ownership target " +
                                     (rootfs / relative).string() + ": " + core::errno_text(errno));
        }
        const std::string key = normalize_archive_path(relative.generic_string());
        if (key.empty() || is_excluded_ownership_path(key))
            continue;
        // A later row of the log wins; rows are visited by path, so an entry
        // reached through a link only fills a path no direct row recorded.
        if (key == path || !ownership.contains(key))
            ownership.insert_or_assign(key, entry);
    }
    return ownership;
}

/// @brief Refuses a logs directory that cannot give the owners a rootless build recorded.
///
/// @details A rootfs built before alfs-next kept its ownership map in `var/lib/alfs` has the
/// map in its build's logs directory, next to the checkpoint `build-state.json` (the map
/// appears with the first chroot step). Without it, `deploy` and `image` make root the owner
/// of every file, which is right only when no chroot step recorded an owner. A logs directory
/// holding neither file (such as the default `./logs` of another working directory) next to
/// such a rootfs that alfs-next built would silently give root the home directories and the
/// files of service accounts, so it is refused. A rootfs with its own map needs no logs.
///
/// @param log_dir Logs directory expected to hold `ownership-map.tsv`; empty reads no map.
/// @param rootfs Root filesystem whose owners the map records.
/// @throws std::runtime_error If @p rootfs has no ownership map and @p log_dir holds neither
///         file while @p rootfs holds `var/lib/alfs/installed.json`, or one of these files
///         cannot be inspected.
void require_ownership_logs(const std::filesystem::path &log_dir,
                            const std::filesystem::path &rootfs)
{
    if (log_dir.empty() || has_ownership_map(rootfs))
        return;
    for (const char *name : {"ownership-map.tsv", "build-state.json"})
    {
        std::error_code error;
        const std::filesystem::file_status status =
            std::filesystem::symlink_status(log_dir / name, error);
        if (status.type() == std::filesystem::file_type::not_found)
            continue;
        if (error)
            throw std::runtime_error("Unable to inspect " + (log_dir / name).string() + ": " +
                                     error.message());
        return;
    }
    // Build commands may have planted links in the rootfs: look inside it.
    const core::FileDescriptor state = core::open_directory_in_root(rootfs, "var/lib/alfs", false);
    if (!state)
        return;
    struct stat database{};
    if (::fstatat(state.get(), "installed.json", &database, AT_SYMLINK_NOFOLLOW) != 0)
    {
        if (errno == ENOENT)
            return;
        throw std::runtime_error("Unable to inspect " +
                                 (rootfs / "var/lib/alfs/installed.json").string() + ": " +
                                 core::errno_text(errno));
    }
    throw std::runtime_error(rootfs.string() + " has no ownership map in var/lib/alfs, and " +
                             core::absolute_normal_path(log_dir).string() +
                             " holds no ownership-map.tsv and no build-state.json, so the "
                             "owners its build recorded are unknown and every file would belong "
                             "to root. Pass --logs with the logs directory of that build.");
}

/// @brief Packages rootfs and rewrites archive owners from the rootless ownership map.
///
/// @param plan Build metadata embedded in the resulting archive.
/// @param rootfs Target root filesystem to package.
/// @param output_file Destination compressed tar archive.
/// @param log_dir Logs directory of the build, read for the ownership map only when the rootfs
///        has none (see recorded_ownership()).
/// @return None.
/// @throws std::runtime_error If tar creation, ownership rewriting, or compression fails.
void export_rootfs(const core::BuildPlan &plan, const std::filesystem::path &rootfs,
                   const std::filesystem::path &output_file, const std::filesystem::path &log_dir)
{
    namespace fs = std::filesystem;
    fs::create_directories(output_file.parent_path());
    const fs::path canonical_rootfs = fs::weakly_canonical(rootfs);
    const fs::path canonical_output = fs::weakly_canonical(output_file);
    const fs::path relative_output = canonical_output.lexically_relative(canonical_rootfs);
    if (relative_output.empty() || *relative_output.begin() != "..")
        throw std::runtime_error("Artifact output must be outside the target root filesystem.");

    const std::map<std::string, ArchiveOwnership> ownership = rootfs_ownership(rootfs, log_dir);
    const ArchiveAccountNames account_names = load_archive_account_names(rootfs);

    const fs::path staging_dir = create_staging_directory(output_file);
    const fs::path metadata_path = write_build_metadata(plan, staging_dir);
    const fs::path temporary_file = staging_dir / "rootfs.tar.zst";
    try
    {
        write_rootfs_archive(rootfs, temporary_file, metadata_path, ownership, account_names);
    }
    catch (...)
    {
        std::error_code cleanup_error;
        fs::remove_all(staging_dir, cleanup_error);
        throw;
    }
    move_archive_into_place(staging_dir, temporary_file, output_file);
}
} // namespace detail

} // namespace alfs::runner
