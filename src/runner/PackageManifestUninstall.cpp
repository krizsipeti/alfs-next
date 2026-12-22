#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"
#include "PackageManifestDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
/// @brief Distinct directories that have been changed by unlinks.
using ChangedDirectories = std::set<std::string>;

/// @brief Remembers a directory until its changes are durably synced.
/// @param directories Directories to sync before returning.
/// @param path Relative directory path under the rootfs.
/// @throws std::bad_alloc If the path cannot be stored.
void remember_changed_directory(ChangedDirectories &directories, const std::string &path)
{
    directories.insert(path);
}

/// @brief Durably syncs and forgets all directories changed so far.
/// @param rootfs Root directory used to resolve changed paths safely.
/// @param directories Relative directories that need syncing.
/// @throws std::runtime_error If a directory cannot be synced.
void sync_changed_directories(const std::filesystem::path &rootfs, ChangedDirectories &directories)
{
    for (const std::string &relative_path : directories)
    {
        const core::FileDescriptor directory =
            core::open_directory_in_root(rootfs, relative_path, false);
        if (!directory)
            continue;
        const std::filesystem::path display_path = rootfs / relative_path;
        int result = 0;
        do
        {
            result = ::fsync(directory.get());
        } while (result != 0 && errno == EINTR);
        if (result != 0)
            throw std::runtime_error("Failed to sync directory " + display_path.string() + ": " +
                                     core::errno_text(errno));
    }
    directories.clear();
}

/// @brief Computes the SHA-256 of a regular file below an open directory, for removal.
///
/// @details A file its owner cannot read (a rootless build's mode 0111
/// `sudo`, for one) gets owner read permission just long enough to be opened,
/// as the manifest capture does (open_with_temporary_owner_read()), so such a
/// file can still be verified unchanged and removed. The mode is changed
/// through `/proc/self/fd` of an `O_PATH` descriptor of the very inode that
/// was inspected, never through a name a link could replace.
///
/// @param parent Open directory holding the file.
/// @param name File name in @p parent.
/// @param info Status of the file, from fstatat() without following a link.
/// @return The digest, or an empty string when the file cannot be read.
/// @throws None.
std::string digest_for_removal(int parent, const std::string &name,
                               const struct stat &info) noexcept
{
    try
    {
        const core::FileDescriptor handle(
            ::openat(parent, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat current{};
        if (!handle || ::fstat(handle.get(), &current) != 0 || !S_ISREG(current.st_mode) ||
            current.st_dev != info.st_dev || current.st_ino != info.st_ino)
            return {};
        const std::string proc_path = "/proc/self/fd/" + std::to_string(handle.get());
        core::FileDescriptor file(::open(proc_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        const mode_t original_mode = current.st_mode & 07777;
        if (!file && (errno == EACCES || errno == EPERM) && current.st_uid == ::geteuid() &&
            (original_mode & S_IRUSR) == 0 &&
            ::chmod(proc_path.c_str(), original_mode | S_IRUSR) == 0)
        {
            file =
                core::FileDescriptor(::open(proc_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
            // The open descriptor keeps its read access: restore the mode at once.
            if (::chmod(proc_path.c_str(), original_mode) != 0)
                std::cerr << "[WARN] Unable to restore the mode of " << name << ": "
                          << core::errno_text(errno) << '\n';
        }
        if (!file)
            return {};
        return compute_fd_sha256(file.get());
    }
    catch (const std::exception &)
    {
        return {};
    }
}

/// @brief Progress of one uninstall: the rootfs, the directories to sync, and the count.
struct UninstallState
{
    /// @brief Normalized rootfs.
    std::filesystem::path norm_rootfs;
    /// @brief Whether changed directories are synced before the uninstall returns.
    bool sync_directories = false;
    /// @brief Directories changed by unlinks and not synced yet.
    ChangedDirectories changed_directories;
    /// @brief Entries removed so far.
    std::size_t removed_count = 0;
};

/// @brief A manifest entry found in the rootfs.
struct FoundEntry
{
    /// @brief Parent directory, opened inside the rootfs.
    core::FileDescriptor parent;
    /// @brief Name of the entry in its parent directory.
    std::string name;
    /// @brief Parent directory relative to the rootfs root.
    std::string parent_path;
    /// @brief Full path of the entry, for messages.
    std::filesystem::path target;
    /// @brief Status of the entry itself, from fstatat() without following a link.
    struct stat info{};
};

/// @brief Tells whether an uninstall leaves a manifest entry alone without looking at the
/// rootfs: the root, `/sources`, `/tmp`, protected paths, and preexisting entries other than
/// directories.
/// @param entry Manifest entry.
/// @param protected_paths Paths that must be kept.
/// @return True when the entry stays.
/// @throws None.
bool skips_entry(const TrackedFile &entry, const std::set<std::string> &protected_paths)
{
    if (entry.path.empty() || entry.path == "/")
        return true;
    if (entry.path == "/sources" || entry.path.starts_with("/sources/") || entry.path == "/tmp" ||
        entry.path.starts_with("/tmp/"))
        return true;
    if (protected_paths.contains(entry.path))
        return true;
    if (entry.preexisting && entry.type != "dir")
        return true;
    return false;
}

/// @brief Finds a manifest entry in the rootfs, resolving its parent inside the rootfs.
/// @details A missing entry has nothing to remove, but with `sync_directories` its
/// directory is still synced: an interrupted replay may have unlinked it already.
/// @param entry Manifest entry.
/// @param state Rootfs and the directories to sync.
/// @return The entry, or nothing when it or its parent directory is missing.
/// @throws std::runtime_error If the path escapes the rootfs or the entry cannot be inspected.
std::optional<FoundEntry> find_entry(const TrackedFile &entry, UninstallState &state)
{
    const std::string rel_str = entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
    std::filesystem::path rel = std::filesystem::path(rel_str).lexically_normal();
    if (!rel.has_filename() && rel.has_parent_path())
        rel = rel.parent_path();
    if (rel.empty() || rel == "." || rel.is_absolute() || *rel.begin() == "..")
        throw std::runtime_error("Manifest path escapes rootfs: " + entry.path);

    const std::filesystem::path target = (state.norm_rootfs / rel).lexically_normal();
    if (!is_same_or_under(target, state.norm_rootfs))
        throw std::runtime_error("Resolved manifest path escapes rootfs: " + target.string());

    // Resolve the parent inside the target, as the chroot would: a link
    // that a package planted on the way (even an absolute one) never
    // leads a removal onto the host.
    core::FileDescriptor parent =
        core::open_directory_in_root(state.norm_rootfs, rel.parent_path(), false);
    if (!parent)
        return std::nullopt;
    const std::string name = rel.filename().string();
    const std::string parent_path = rel.parent_path().string();
    struct stat info{};
    if (::fstatat(parent.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        const int error = errno;
        if (error == ENOENT || error == ENOTDIR)
        {
            // A previous interrupted replay may already have unlinked this entry but not
            // reached its directory fsync. Syncing even an absent manifest path makes that
            // replay durable before the journal can be removed.
            if (state.sync_directories)
                remember_changed_directory(state.changed_directories, parent_path);
            return std::nullopt;
        }
        throw std::runtime_error("Failed to stat manifest target " + target.string() + ": " +
                                 core::errno_text(error));
    }
    return FoundEntry{.parent = std::move(parent),
                      .name = name,
                      .parent_path = parent_path,
                      .target = target,
                      .info = info};
}

/// @brief Removes a directory entry when it is empty and not a standard system directory.
/// @param entry Manifest entry of type `dir`.
/// @param found The entry in the rootfs.
/// @param state Rootfs, the directories to sync, and the count.
/// @throws std::runtime_error If syncing fails, or removing fails for another reason than
///         the directory not being empty or gone.
void remove_directory_entry(const TrackedFile &entry, const FoundEntry &found,
                            UninstallState &state)
{
    static const std::set<std::string> protected_system_dirs = {
        "/bin",           "/boot",     "/dev",       "/etc",       "/home",      "/lib",
        "/lib32",         "/lib64",    "/mnt",       "/opt",       "/proc",      "/root",
        "/run",           "/sbin",     "/srv",       "/sys",       "/usr",       "/usr/bin",
        "/usr/include",   "/usr/lib",  "/usr/lib32", "/usr/lib64", "/usr/local", "/usr/local/bin",
        "/usr/local/lib", "/usr/sbin", "/usr/share", "/var",       "/var/lib",   "/var/log"};
    if (protected_system_dirs.contains(entry.path))
        return;
    if (!S_ISDIR(found.info.st_mode))
        return;
    // Only an empty directory goes; the kernel checks that atomically. Flush any
    // children already unlinked before this directory entry can disappear.
    if (state.sync_directories)
        sync_changed_directories(state.norm_rootfs, state.changed_directories);
    if (::unlinkat(found.parent.get(), found.name.c_str(), AT_REMOVEDIR) == 0)
    {
        if (state.sync_directories)
            remember_changed_directory(state.changed_directories, found.parent_path);
        ++state.removed_count;
        return;
    }
    const int error = errno;
    if (error == ENOTEMPTY || error == EEXIST || error == ENOENT)
        return;
    throw std::runtime_error("Failed to remove directory " + found.target.string() + ": " +
                             core::errno_text(error));
}

/// @brief Tells whether a file or symbolic link is still what the manifest recorded: the
/// same type, and the same SHA-256 or link target.
/// @details Prints a `[KEEP]` line saying why when it is not.
/// @param entry Manifest entry.
/// @param found The entry in the rootfs.
/// @return True when the entry may be removed.
/// @throws None.
bool is_recorded_file(const TrackedFile &entry, const FoundEntry &found)
{
    // Keep any replacement whose type differs from the manifest entry.
    const bool regular_file = S_ISREG(found.info.st_mode);
    const bool symbolic_link = S_ISLNK(found.info.st_mode);
    if ((entry.type == "file" && !regular_file) || (entry.type == "symlink" && !symbolic_link) ||
        (entry.type != "file" && entry.type != "symlink"))
    {
        std::cerr << "[KEEP] " << entry.path
                  << " has a different file type than recorded; not removed\n";
        return false;
    }

    if (entry.type == "file")
    {
        const bool real_digest =
            entry.sha256.size() == 64 &&
            entry.sha256.find_first_not_of("0123456789abcdef") == std::string::npos;
        if (!real_digest)
        {
            std::cerr << "[KEEP] " << entry.path
                      << " has no verifiable recorded digest; not removed\n";
            return false;
        }
        const std::string current_digest =
            digest_for_removal(found.parent.get(), found.name, found.info);
        if (current_digest.empty() || current_digest != entry.sha256)
        {
            std::cerr << "[KEEP] " << entry.path
                      << " could not be verified unchanged; not removed\n";
            return false;
        }
    }
    else
    {
        std::vector<char> target_buffer(entry.symlink_target.size() + 1);
        const ssize_t target_size = ::readlinkat(found.parent.get(), found.name.c_str(),
                                                 target_buffer.data(), target_buffer.size());
        if (target_size < 0 ||
            static_cast<std::size_t>(target_size) != entry.symlink_target.size() ||
            std::string_view(target_buffer.data(), static_cast<std::size_t>(target_size)) !=
                entry.symlink_target)
        {
            std::cerr << "[KEEP] " << entry.path
                      << " has a different or unverifiable symlink target; not removed\n";
            return false;
        }
    }
    return true;
}

/// @brief Removes a file or symbolic link entry when it is still what the manifest recorded.
/// @param entry Manifest entry.
/// @param found The entry in the rootfs.
/// @param state The directories to sync, and the count.
/// @throws std::runtime_error If removing fails for another reason than the entry being gone.
void remove_file_entry(const TrackedFile &entry, const FoundEntry &found, UninstallState &state)
{
    if (!is_recorded_file(entry, found))
        return;
    if (::unlinkat(found.parent.get(), found.name.c_str(), 0) == 0)
    {
        if (state.sync_directories)
            remember_changed_directory(state.changed_directories, found.parent_path);
        ++state.removed_count;
        return;
    }
    const int error = errno;
    if (error != ENOENT)
        throw std::runtime_error("Failed to remove file " + found.target.string() + ": " +
                                 core::errno_text(error));
}

} // namespace

std::size_t uninstall_package_manifest(const PackageManifest &manifest,
                                       const std::filesystem::path &rootfs,
                                       const std::set<std::string> &protected_paths,
                                       bool sync_directories)
{
    const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
    std::vector<TrackedFile> sorted_files = manifest.files;
    std::ranges::sort(sorted_files, [](const TrackedFile &lhs, const TrackedFile &rhs)
                      { return lhs.path > rhs.path; });

    UninstallState state{.norm_rootfs = norm_rootfs,
                         .sync_directories = sync_directories,
                         .changed_directories = {},
                         .removed_count = 0};
    for (const TrackedFile &entry : sorted_files)
    {
        if (skips_entry(entry, protected_paths))
            continue;
        const std::optional<FoundEntry> found = find_entry(entry, state);
        if (!found)
            continue;
        if (entry.type == "dir")
            remove_directory_entry(entry, *found, state);
        else // A file or a symbolic link.
            remove_file_entry(entry, *found, state);
    }
    if (sync_directories)
        sync_changed_directories(norm_rootfs, state.changed_directories);
    return state.removed_count;
}

} // namespace alfs::runner
