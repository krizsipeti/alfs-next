#include "alfs/runner/RootfsDeploy.hpp"

#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PendingFile.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Builds an error message with the text of `errno`.
/// @param what What failed, with the path.
/// @return Message such as `Unable to write /x: No space left on device`.
/// @throws None.
std::string system_error_text(const std::string &what, int error = 0)
{
    return what + ": " + std::generic_category().message(error != 0 ? error : errno);
}

/// @brief Reads the status of a path without following a final symbolic link.
/// @param path Path to inspect.
/// @param status Receives the status.
/// @return True when the path exists.
/// @throws None.
bool lstat_path(const std::filesystem::path &path, struct stat &status)
{
    return ::lstat(path.c_str(), &status) == 0;
}

/// @brief Tells whether two timestamps are equal.
/// @param left First time.
/// @param right Second time.
/// @return True for the same second and nanosecond.
/// @throws None.
bool same_time(const struct timespec &left, const struct timespec &right)
{
    return left.tv_sec == right.tv_sec && left.tv_nsec == right.tv_nsec;
}

/// @brief Copies the data of one open file to another.
/// @param source Readable descriptor.
/// @param destination Writable descriptor.
/// @return 0 when everything was copied, else the `errno` of the failure.
/// @throws None.
int copy_data(int source, int destination)
{
    std::vector<char> buffer(std::size_t{1} << 20U);
    while (true)
    {
        const ssize_t got = ::read(source, buffer.data(), buffer.size());
        if (got == 0)
            return 0;
        if (got < 0)
        {
            if (errno == EINTR)
                continue;
            return errno;
        }
        for (ssize_t written = 0; written < got;)
        {
            const ssize_t put = ::write(destination, buffer.data() + written,
                                        static_cast<std::size_t>(got - written));
            if (put < 0 && errno == EINTR)
                continue;
            if (put <= 0)
                return put < 0 ? errno : EIO;
            written += put;
        }
    }
}

/// @brief Lists the names in a directory, sorted.
///
/// @details Fails instead of returning a partial list: with `--delete` an
/// unreadable rootfs directory would otherwise empty its target directory.
///
/// @param directory Directory to read.
/// @return Entry names.
/// @throws std::runtime_error If the directory cannot be read.
std::vector<std::string> sorted_names(const std::filesystem::path &directory)
{
    std::vector<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator entries(directory, error), end;
         !error && entries != end; entries.increment(error))
        names.push_back(entries->path().filename().string());
    if (error)
        throw std::runtime_error("Unable to read the directory " + directory.string() + ": " +
                                 error.message());
    std::ranges::sort(names);
    return names;
}

/// @brief Finds a mount point at or below a target entry.
///
/// @details An entry is a mount point when `is_mount_point` says so or when
/// its device differs from the directory holding the removed entry. Symbolic
/// links are not followed. A directory that cannot be read is not searched;
/// removing it fails on its own.
///
/// @param path Target entry that is about to be removed.
/// @return The first mount point found, or nothing.
/// @throws None.
std::optional<std::filesystem::path> find_mount(const std::filesystem::path &path)
{
    struct stat parent{};
    struct stat status{};
    if (!lstat_path(path.parent_path(), parent) || !lstat_path(path, status))
        return std::nullopt;
    if (status.st_dev != parent.st_dev || is_mount_point(path))
        return path;
    if (!S_ISDIR(status.st_mode))
        return std::nullopt;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator entries(path, error), end;
         !error && entries != end; entries.increment(error))
    {
        struct stat entry{};
        if (!lstat_path(entries->path(), entry) || S_ISLNK(entry.st_mode))
            continue;
        if (entry.st_dev != parent.st_dev || is_mount_point(entries->path()))
            return entries->path();
    }
    return std::nullopt;
}

/// @brief Names the file system of a written path as it lies on the target.
///
/// @details Walks up from the path (a directory, or the bind-mounted file
/// itself) to the mount it lies on, so a file system mounted below the
/// target is named by its mount point (`/boot/efi`); without one on the way
/// the answer is `/`, the target's own file system.
///
/// @param written Directory or file of the file system, at or below the target.
/// @param target Deployment target.
/// @return Target-relative mount name, `/` for the target's own file system.
/// @throws None.
std::string file_system_name(const std::filesystem::path &written,
                             const std::filesystem::path &target)
{
    std::filesystem::path mount = written;
    while (mount != target && !is_mount_point(mount))
        mount = mount.parent_path();
    if (mount == target)
        return "/";
    return "/" + mount.lexically_relative(target).generic_string();
}

/// @brief Loads the recorded owners a deployment gives the target's files.
///
/// @param options Checked deployment settings.
/// @details The owners come from the rootfs's own ownership map; a rootfs built before
/// alfs-next kept the map there has it in @ref DeployOptions::log_dir.
///
/// @param options Checked deployment settings.
/// @return Owners keyed by in-chroot path; empty without @ref DeployOptions::apply_owners.
/// @throws std::runtime_error If the rootfs has no map and the logs directory holds neither the
///         map nor the build's checkpoint next to a rootfs alfs-next built, or the map cannot be
///         read.
std::map<std::string, ArchiveOwnership> deployment_owners(const DeployOptions &options)
{
    if (!options.apply_owners)
        return {};
    return detail::rootfs_ownership(options.rootfs, options.log_dir);
}

/// @brief One deployment: the settings, recorded owners, and counts.
class DeployRun
{
public:
    /// @brief Prepares a deployment.
    /// @param options Checked deployment settings.
    /// @throws std::runtime_error If the ownership map cannot be read, or the rootfs has none and
    ///         the logs directory holds neither it nor the build's checkpoint
    ///         (`detail::require_ownership_logs`).
    explicit DeployRun(const DeployOptions &options)
        : options_(options)
        , owners_(deployment_owners(options))
    {
        if (options.sources_dir.empty())
            return;
        const std::filesystem::path relative = std::filesystem::absolute(options.sources_dir)
                                                   .lexically_normal()
                                                   .lexically_relative(options.rootfs);
        if (!relative.empty() && *relative.begin() != "..")
            sources_relative_ = relative;
    }

    /// @brief Deploys the whole rootfs.
    /// @return Counts of the changes.
    /// @throws std::runtime_error If a file cannot be read or written.
    DeployResult run()
    {
        struct stat root{};
        if (!lstat_path(options_.rootfs, root) || !S_ISDIR(root.st_mode))
            throw std::runtime_error("Root filesystem directory does not exist: " +
                                     options_.rootfs.string());
        struct stat target{};
        if (!lstat_path(options_.target, target))
            throw std::runtime_error(
                system_error_text("Unable to inspect " + options_.target.string()));
        target_device_ = target.st_dev;
        deploy_directory({}, root);
        if (!options_.dry_run)
            flush_written();
        return std::move(result_);
    }

private:
    /// @brief Returns the owner a target path gets.
    /// @param relative Path relative to the rootfs.
    /// @return Recorded UID and GID, else the defaults.
    /// @throws None.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t>
    owner_of(const std::filesystem::path &relative) const
    {
        const std::string key = "/" + relative.generic_string();
        const auto found = owners_.find(relative.empty() ? std::string("/") : key);
        if (found == owners_.end())
            return {options_.default_uid, options_.default_gid};
        return {static_cast<std::uint32_t>(found->second.uid),
                static_cast<std::uint32_t>(found->second.gid)};
    }

    /// @brief Gives a target entry the owner, mode, attributes, and time of its source.
    ///
    /// @details Records the file system of the entry itself, so the final
    /// flush covers a run that changed only metadata — including a regular
    /// file bind-mounted from another file system.
    ///
    /// @param relative Path relative to the rootfs and the target.
    /// @param source Status of the source entry.
    /// @throws std::runtime_error If the metadata cannot be set or synchronized.
    void apply_metadata(const std::filesystem::path &relative, const struct stat &source)
    {
        if (options_.dry_run)
            return;
        const std::filesystem::path path = options_.target / relative;
        struct stat current{};
        if (!lstat_path(path, current))
            return;
        const bool link = S_ISLNK(source.st_mode);
        const auto [uid, gid] = owner_of(relative);
        // chown clears set-user-ID and set-group-ID bits and security.capability,
        // so the mode and the extended attributes come after it. The attribute
        // copier temporarily opens a read-only destination and restores this mode.
        bool chowned = false;
        if (options_.apply_owners && (current.st_uid != uid || current.st_gid != gid))
        {
            if (::lchown(path.c_str(), uid, gid) != 0)
                throw std::runtime_error(
                    system_error_text("Unable to set the owner of " + path.string()));
            chowned = true;
        }
        if (!link && (chowned || (current.st_mode & 07777U) != (source.st_mode & 07777U)) &&
            ::chmod(path.c_str(), source.st_mode & 07777U) != 0)
            throw std::runtime_error(
                system_error_text("Unable to set the mode of " + path.string()));
        try
        {
            copy_extended_attributes(options_.rootfs / relative, path);
        }
        catch (const std::runtime_error &error)
        {
            throw std::runtime_error("Unable to synchronize extended attributes for " +
                                     path.string() + ": " + error.what());
        }
        if (!same_time(current.st_mtim, source.st_mtim))
        {
            const std::array<struct timespec, 2> times{source.st_atim, source.st_mtim};
            if (::utimensat(AT_FDCWD, path.c_str(), times.data(), link ? AT_SYMLINK_NOFOLLOW : 0) !=
                0)
                throw std::runtime_error(
                    system_error_text("Unable to set the time of " + path.string()));
        }
        note_metadata_written(path);
    }

    /// @brief Reads the status of a target entry as the run has left the target so far.
    ///
    /// @details Inside a directory this run creates there is nothing yet. A
    /// dry run creates and removes nothing, so without this it would look
    /// through a symbolic link or file it only pretended to replace by a
    /// directory, and count what lies behind the link.
    ///
    /// @param path Target path.
    /// @param status Receives the status.
    /// @return True when the entry exists.
    /// @throws None.
    bool target_entry(const std::filesystem::path &path, struct stat &status) const
    {
        return !in_new_directory_ && lstat_path(path, status);
    }

    /// @brief Returns a target path relative to the target, as `/x/y`.
    /// @param path Path below the target.
    /// @return Absolute path inside the deployed system.
    /// @throws None.
    [[nodiscard]] std::string target_relative(const std::filesystem::path &path) const
    {
        return "/" + path.lexically_relative(options_.target).generic_string();
    }

    /// @brief Removes a target entry (recursively for a directory).
    ///
    /// @details Never crosses a mount point: an entry that is or holds one
    /// stops the deployment, so a mounted file system is never emptied.
    ///
    /// @param path Target path.
    /// @throws std::runtime_error If it holds a mount point or cannot be removed.
    void remove_target(const std::filesystem::path &path)
    {
        if (const auto mount = find_mount(path))
            throw std::runtime_error("Unable to replace " + path.string() + ": " + mount->string() +
                                     " is a mounted file system; unmount it first");
        ++result_.removed;
        if (options_.dry_run)
            return;
        std::error_code error;
        std::filesystem::remove_all(path, error);
        if (error)
            throw std::runtime_error("Unable to remove " + path.string() + ": " + error.message());
        note_entry_written(path);
    }

    /// @brief Deploys one rootfs entry by its type.
    /// @param relative Path relative to the rootfs.
    /// @throws std::runtime_error If it cannot be deployed.
    void deploy_entry(const std::filesystem::path &relative)
    {
        struct stat source{};
        if (!lstat_path(options_.rootfs / relative, source))
            throw std::runtime_error(
                system_error_text("Unable to inspect " + (options_.rootfs / relative).string()));
        if (S_ISDIR(source.st_mode))
            deploy_directory(relative, source);
        else if (S_ISREG(source.st_mode))
            deploy_file(relative, source);
        else if (S_ISLNK(source.st_mode))
            deploy_symlink(relative, source);
        else
            result_.skipped.push_back("/" + relative.generic_string());
    }

    /// @brief Deploys a directory, its contents in sorted order, and then its metadata.
    /// @param relative Path relative to the rootfs; empty for the root.
    /// @param source Status of the source directory.
    /// @throws std::runtime_error If an entry cannot be deployed.
    void deploy_directory(const std::filesystem::path &relative, const struct stat &source)
    {
        const std::filesystem::path path = options_.target / relative;
        struct stat current{};
        bool exists = target_entry(path, current);
        if (exists && !S_ISDIR(current.st_mode))
        {
            remove_target(path);
            exists = false;
        }
        if (!exists)
        {
            ++result_.created_directories;
            if (!options_.dry_run)
            {
                if (::mkdir(path.c_str(), 0700) != 0)
                    throw std::runtime_error(
                        system_error_text("Unable to create " + path.string()));
                note_entry_written(path);
            }
        }
        // --delete cleans only the target's own file system: a mounted one
        // below it (an ESP at /boot/efi, a separate /home) is only written to.
        const bool outer_mount = on_other_mount_;
        const bool outer_new = in_new_directory_;
        in_new_directory_ = in_new_directory_ || !exists;
        const bool mounted = !relative.empty() && exists &&
                             (current.st_dev != target_device_ || is_mount_point(path));
        if (mounted && !on_other_mount_ && options_.remove_extra)
            result_.kept_mounts.push_back("/" + relative.generic_string());
        on_other_mount_ = on_other_mount_ || mounted;
        std::set<std::string> deployed;
        for (const std::string &name : sorted_names(options_.rootfs / relative))
        {
            const std::filesystem::path child = relative / name;
            if (deploy_excludes(child, sources_relative_))
                continue;
            deployed.insert(name);
            deploy_entry(child);
        }
        if (options_.remove_extra && exists && !on_other_mount_)
            remove_extra_entries(relative, deployed);
        on_other_mount_ = outer_mount;
        in_new_directory_ = outer_new;
        apply_metadata(relative, source);
    }

    /// @brief Removes the target entries of a directory that the rootfs does not have.
    /// @param relative Directory relative to the rootfs.
    /// @param deployed Names deployed from the rootfs.
    /// @throws std::runtime_error If an entry cannot be removed.
    void remove_extra_entries(const std::filesystem::path &relative,
                              const std::set<std::string> &deployed)
    {
        for (const std::string &name : sorted_names(options_.target / relative))
        {
            const std::filesystem::path child = relative / name;
            if (deployed.contains(name) || deploy_excludes(child, sources_relative_) ||
                (relative.empty() && name == "lost+found"))
                continue;
            if (const auto mount = find_mount(options_.target / child))
            {
                result_.kept_mounts.push_back(target_relative(*mount));
                continue;
            }
            remove_target(options_.target / child);
        }
    }

    /// @brief Deploys a regular file unless the target already has its content.
    /// @param relative Path relative to the rootfs.
    /// @param source Status of the source file.
    /// @throws std::runtime_error If the file cannot be copied.
    void deploy_file(const std::filesystem::path &relative, const struct stat &source)
    {
        const std::filesystem::path path = options_.target / relative;
        if (source.st_nlink > 1 && link_to_earlier_copy(relative, source))
            return;
        struct stat current{};
        const bool exists = target_entry(path, current);
        if (exists && S_ISREG(current.st_mode) && current.st_size == source.st_size &&
            same_time(current.st_mtim, source.st_mtim))
        {
            ++result_.unchanged_files;
            apply_metadata(relative, source);
            return;
        }
        if (exists && S_ISDIR(current.st_mode))
            remove_target(path);
        ++result_.copied_files;
        result_.copied_bytes += static_cast<std::uint64_t>(source.st_size);
        if (!options_.dry_run)
            copy_file(relative, source);
    }

    /// @brief Makes a further name of a hard-linked file a hard link on the target too.
    /// @param relative Path relative to the rootfs.
    /// @param source Status of the source file.
    /// @return True when an earlier name was deployed and this one now links to it.
    /// @throws std::runtime_error If the link cannot be created.
    bool link_to_earlier_copy(const std::filesystem::path &relative, const struct stat &source)
    {
        const auto key = std::make_pair(source.st_dev, source.st_ino);
        const auto earlier = hard_links_.find(key);
        if (earlier == hard_links_.end())
        {
            hard_links_.emplace(key, relative);
            return false;
        }
        const std::filesystem::path path = options_.target / relative;
        const std::filesystem::path first = options_.target / earlier->second;
        struct stat current{};
        struct stat first_status{};
        if (target_entry(path, current) && lstat_path(first, first_status) &&
            current.st_ino == first_status.st_ino && current.st_dev == first_status.st_dev)
        {
            ++result_.unchanged_files;
            return true;
        }
        if (target_entry(path, current))
            remove_target(path);
        ++result_.hard_links;
        if (options_.dry_run)
            return true;
        if (::link(first.c_str(), path.c_str()) != 0)
            throw std::runtime_error(system_error_text("Unable to link " + path.string()));
        note_entry_written(path);
        return true;
    }

    /// @brief Writes a file through an owned, unique temporary file renamed over the target.
    /// @param relative Path relative to the rootfs.
    /// @param source Status of the source file.
    /// @throws std::runtime_error If the file cannot be read or written.
    void copy_file(const std::filesystem::path &relative, const struct stat &source)
    {
        const std::filesystem::path from = options_.rootfs / relative;
        const std::filesystem::path path = options_.target / relative;
        const core::FileDescriptor input(open_owned_file_for_reading(from));
        PendingFile temporary(path, ".alfs-deploy-");
        int copy_error = copy_data(input.get(), temporary.descriptor());
        if (const int close_error = temporary.close(); copy_error == 0)
            copy_error = close_error;
        if (copy_error != 0)
            throw std::runtime_error(
                system_error_text("Unable to write " + path.string(), copy_error));
        temporary.commit();
        apply_metadata(relative, source);
    }

    /// @brief Deploys a symbolic link unless the target has the same one.
    /// @param relative Path relative to the rootfs.
    /// @param source Status of the source link.
    /// @throws std::runtime_error If the link cannot be read or created.
    void deploy_symlink(const std::filesystem::path &relative, const struct stat &source)
    {
        const std::filesystem::path path = options_.target / relative;
        std::error_code error;
        const std::filesystem::path destination =
            std::filesystem::read_symlink(options_.rootfs / relative, error);
        if (error)
            throw std::runtime_error("Unable to read link " +
                                     (options_.rootfs / relative).string() + ": " +
                                     error.message());
        struct stat current{};
        if (target_entry(path, current))
        {
            if (S_ISLNK(current.st_mode) &&
                std::filesystem::read_symlink(path, error) == destination && !error)
            {
                apply_metadata(relative, source);
                return;
            }
            remove_target(path);
        }
        ++result_.links;
        if (options_.dry_run)
            return;
        if (::symlink(destination.c_str(), path.c_str()) != 0)
            throw std::runtime_error(system_error_text("Unable to create link " + path.string()));
        apply_metadata(relative, source);
    }

    /// @brief Records the file system a directory entry change wrote.
    ///
    /// @details Creating or removing an entry changes the directory that
    /// holds it, so its file system is recorded through that directory: a
    /// removed entry has no status of its own, and a new one (or a hard or
    /// symbolic link) lies on its parent's file system anyway. The first
    /// write names each file system. Real runs only: a dry run writes
    /// nothing and flushes nothing.
    ///
    /// @param path Target path that was created, linked, or removed.
    /// @throws None.
    void note_entry_written(const std::filesystem::path &path)
    {
        struct stat status{};
        if (lstat_path(path.parent_path(), status))
            written_filesystems_.try_emplace(status.st_dev, path.parent_path());
    }

    /// @brief Records the file system a metadata change to an entry wrote.
    ///
    /// @details Owner, mode, times, and attributes live on the file system
    /// of the entry itself, which for a regular file bind-mounted from
    /// elsewhere is not the one holding its name. A directory is recorded
    /// as itself, a file only when it lies on another file system (it must
    /// be opened for the flush then), anything else through the directory
    /// holding it, which stays openable. Real runs only: a dry run writes
    /// nothing and flushes nothing.
    ///
    /// @param path Target entry whose metadata was set.
    /// @throws None.
    void note_metadata_written(const std::filesystem::path &path)
    {
        struct stat status{};
        if (!lstat_path(path, status))
            return;
        struct stat parent{};
        const bool held_by_parent =
            lstat_path(path.parent_path(), parent) && parent.st_dev == status.st_dev;
        const std::filesystem::path representative =
            !held_by_parent || S_ISDIR(status.st_mode) ? path : path.parent_path();
        written_filesystems_.try_emplace(status.st_dev, representative);
    }

    /// @brief Flushes every file system this run wrote, so the devices hold it all.
    ///
    /// @details One `syncfs` per file system through a directory of it, or
    /// through the file itself when a regular file bind-mounted from
    /// elsewhere was the only entry changed on that file system; the
    /// target's own is flushed even when the run wrote nothing on it. The
    /// mount names go to @ref DeployResult::flushed_filesystems.
    ///
    /// @throws std::runtime_error If a file system cannot be opened or flushed.
    void flush_written()
    {
        std::map<dev_t, std::filesystem::path> file_systems;
        file_systems.try_emplace(target_device_, options_.target);
        for (const auto &written : written_filesystems_)
            file_systems.try_emplace(written.first, written.second);
        for (const auto &file_system : file_systems)
        {
            const std::filesystem::path &representative = file_system.second;
            const int handle = ::open(representative.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (handle < 0)
                throw std::runtime_error(
                    system_error_text("Unable to open " + representative.string()));
            const int sync_error = ::syncfs(handle) == 0 ? 0 : errno;
            ::close(handle);
            if (sync_error != 0)
                throw std::runtime_error(
                    system_error_text("Unable to flush " + representative.string(), sync_error));
            result_.flushed_filesystems.push_back(
                file_system_name(representative, options_.target));
        }
        std::ranges::sort(result_.flushed_filesystems);
    }

    DeployOptions options_;
    std::map<std::string, ArchiveOwnership> owners_;
    std::filesystem::path sources_relative_;
    std::map<std::pair<dev_t, ino_t>, std::filesystem::path> hard_links_;
    /// @brief Device of the target directory: entries on another one are mounted.
    dev_t target_device_{};
    /// @brief File systems this run wrote, each with a path to open it through.
    std::map<dev_t, std::filesystem::path> written_filesystems_;
    /// @brief Whether the directory being deployed lies on a mount below the target.
    bool on_other_mount_ = false;
    /// @brief Whether the directory being deployed is one this run creates (or replaces).
    bool in_new_directory_ = false;
    DeployResult result_;
};

/// @brief Tells whether a directory holds an installed system.
/// @param directory Directory to check.
/// @return True when it has `etc/passwd` or alfs-next's installed database.
/// @throws None.
bool holds_system(const std::filesystem::path &directory)
{
    std::error_code error;
    return std::filesystem::exists(directory / "etc" / "passwd", error) ||
           std::filesystem::exists(directory / "var" / "lib" / "alfs" / "installed.json", error);
}
} // namespace

bool deploy_excludes(const std::filesystem::path &relative,
                     const std::filesystem::path &sources_relative)
{
    const auto first = relative.begin();
    if (first == relative.end())
        return false;
    if (*first == "sources" || (*first == "tmp" && std::next(first) != relative.end()))
        return true;
    // var/lib/alfs/lock: the lock file of versions before the rootfs directory lock.
    if (relative == "var/lib/alfs/lock" || relative == "var/lib/alfs/overlay")
        return true;
    if (sources_relative.empty())
        return false;
    const std::filesystem::path inside = relative.lexically_relative(sources_relative);
    return !inside.empty() && *inside.begin() != "..";
}

void check_deploy_target(const DeployOptions &options)
{
    if (options.target.empty())
        throw std::runtime_error("No deployment target given (--to)");
    std::error_code error;
    const std::filesystem::path target = std::filesystem::weakly_canonical(options.target, error);
    const std::filesystem::path rootfs = std::filesystem::weakly_canonical(options.rootfs, error);
    if (target == target.root_path())
        throw std::runtime_error("Refusing to deploy onto / of the build host");
    if (!std::filesystem::is_directory(target, error))
        throw std::runtime_error("Deployment target " + target.string() +
                                 " is not a directory; mount the target partition there first");
    const auto inside = [](const std::filesystem::path &path, const std::filesystem::path &base)
    {
        const std::filesystem::path relative = path.lexically_relative(base);
        return !relative.empty() && *relative.begin() != "..";
    };
    if (inside(target, rootfs) || inside(rootfs, target))
        throw std::runtime_error("Deployment target " + target.string() +
                                 " overlaps the staged rootfs " + rootfs.string());
    if (options.require_mount && !is_mount_point(target))
        throw std::runtime_error("Deployment target " + target.string() +
                                 " is not a mount point; mount the target partition there "
                                 "first, or give --allow-unmounted for a plain directory");
    if (options.force || holds_system(target))
        return;
    for (const std::string &name : sorted_names(target))
        if (name != "lost+found")
            throw std::runtime_error("Deployment target " + target.string() +
                                     " holds files but no system (no etc/passwd); deploy into an "
                                     "empty partition or give --force");
}

bool is_mount_point(const std::filesystem::path &path)
{
    struct statx info{};
    if (::statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_TYPE, &info) !=
        0)
        return false;
#ifdef STATX_ATTR_MOUNT_ROOT
    if ((info.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0)
        return (info.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0;
#endif
    struct stat status{};
    struct stat parent{};
    return lstat_path(path, status) && lstat_path(path / "..", parent) &&
           (status.st_dev != parent.st_dev ||
            (status.st_ino == parent.st_ino && S_ISDIR(status.st_mode)));
}

DeployResult deploy_rootfs(const DeployOptions &options)
{
    check_deploy_target(options);
    DeployOptions normalized = options;
    normalized.rootfs = std::filesystem::absolute(options.rootfs).lexically_normal();
    normalized.target = std::filesystem::absolute(options.target).lexically_normal();
    DeployRun run(normalized);
    return run.run();
}
} // namespace alfs::runner
