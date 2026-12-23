#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace alfs::runner
{
/// @brief Settings of a deployment of a staged rootfs onto its target.
struct DeployOptions
{
    /// @brief Staged target tree the build made (on fast storage).
    std::filesystem::path rootfs;
    /// @brief Mounted target directory, for example a USB partition.
    std::filesystem::path target;
    /// @brief Logs directory of the build, read for `ownership-map.tsv` only when the rootfs has
    /// no ownership map of its own (built before alfs-next kept it in `var/lib/alfs`).
    std::filesystem::path log_dir;
    /// @brief Sources directory; skipped when it is inside @ref rootfs.
    std::filesystem::path sources_dir;
    /// @brief Removes target entries the rootfs no longer has (after `remove`).
    bool remove_extra = false;
    /// @brief Counts what would change without writing anything.
    bool dry_run = false;
    /// @brief Sets owners: recorded ones from the ownership map, others @ref default_uid.
    ///
    /// Needs root unless every owner is the caller.
    bool apply_owners = true;
    /// @brief Owner of files without a recorded owner (root in the target).
    std::uint32_t default_uid = 0;
    /// @brief Group of files without a recorded group.
    std::uint32_t default_gid = 0;
    /// @brief Deploys into a non-empty directory that holds no system.
    bool force = false;
    /// @brief Refuses a target that is not a mount point.
    ///
    /// A forgotten or failed `mount` would otherwise fill the build host's
    /// own file system. Off for plain staging directories (`image`).
    bool require_mount = true;
};

/// @brief What a deployment changed on the target.
struct DeployResult
{
    /// @brief Regular files written (new or changed).
    std::uint64_t copied_files = 0;
    /// @brief Bytes of the written files.
    std::uint64_t copied_bytes = 0;
    /// @brief Files whose content was already on the target (at most their metadata changed).
    std::uint64_t unchanged_files = 0;
    /// @brief Directories created.
    std::uint64_t created_directories = 0;
    /// @brief Symbolic links created or replaced.
    std::uint64_t links = 0;
    /// @brief Hard links recreated as hard links on the target.
    std::uint64_t hard_links = 0;
    /// @brief Target entries removed (`remove_extra`) or replaced by another type.
    std::uint64_t removed = 0;
    /// @brief Device nodes, sockets, and pipes, which a staged rootfs never needs.
    std::vector<std::string> skipped;
    /// @brief Mounted file systems below the target that `remove_extra` left alone.
    ///
    /// Target paths such as `/boot/efi`: `remove_extra` removes nothing on
    /// them, nor an extra entry that is or holds a mount point.
    std::vector<std::string> kept_mounts;
    /// @brief The file systems the deployment flushed (`syncfs`) before it
    /// reported success, one target-relative mount name each.
    ///
    /// `/` for the target's own file system, `/boot/efi` for a mounted one
    /// the run wrote. Every file system the run wrote appears once; a dry
    /// run writes and flushes nothing, so it stays empty.
    std::vector<std::string> flushed_filesystems;
};

/// @brief Tells whether a rootfs-relative path stays out of the deployed system.
///
/// @details The sources directory, the contents of `/tmp` (the directory
/// itself is deployed), and alfs-next's lock and overlay journal.
///
/// @param relative Path relative to the rootfs, such as `usr/bin/ls`.
/// @param sources_relative Configured sources directory relative to the rootfs, or empty.
/// @return True for a path to skip.
/// @throws None.
[[nodiscard]] bool deploy_excludes(const std::filesystem::path &relative,
                                   const std::filesystem::path &sources_relative);

/// @brief Checks that a deployment cannot hit the wrong directory.
///
/// @details Refuses `/`, the rootfs itself, a target inside the rootfs or
/// containing it, a missing target, (with @ref DeployOptions::require_mount)
/// a target that is not a mount point, and (without @ref DeployOptions::force)
/// a non-empty target that holds no system (`etc/passwd` or alfs-next's
/// installed database).
///
/// @param options Deployment settings.
/// @throws std::runtime_error With the reason when the target is refused.
void check_deploy_target(const DeployOptions &options);

/// @brief Copies a staged rootfs onto its target, writing only what changed.
///
/// @details Walks the rootfs in sorted path order, so a slow USB stick or
/// disk gets sequential writes. A regular file whose size and modification
/// time match the target's is not written again; only its owner, mode, time,
/// and extended attributes are corrected. Attribute synchronization failures
/// abort the deployment instead of leaving stale security metadata behind.
/// Changed files are written to a uniquely created temporary file next to the
/// target and renamed over it, so an interrupted run never leaves a half
/// written file. Temporary-file cleanup is limited to the inode the run
/// created. Hard links stay hard links; symbolic links are recreated;
/// directories get their mode, owner, and time after their contents. Every
/// file system the run wrote is flushed (`syncfs`) at the end — the target's
/// own and any mounted below it, such as an ESP — before the result is
/// reported, so all of them hold the deployment. Removals never cross a mount
/// point: `remove_extra` cleans only the target's own file system, and a
/// target entry of another type that is or holds a mount point stops the
/// deployment instead of being removed.
///
/// @param options Deployment settings (check_deploy_target is applied first).
/// @return Counts of the changes.
/// @throws std::runtime_error If the target is refused, a file cannot be read or written, or
///         the owners of a rootfs without its own ownership map are applied from a
///         @ref DeployOptions::log_dir that holds neither `ownership-map.tsv` nor
///         `build-state.json` while the rootfs holds alfs-next's `var/lib/alfs/installed.json`
///         (every recorded owner would be lost).
[[nodiscard]] DeployResult deploy_rootfs(const DeployOptions &options);

/// @brief Tells whether a path is the root of a mount.
///
/// @details Uses `statx` `STATX_ATTR_MOUNT_ROOT` where the kernel reports it,
/// which also finds a bind mount of the same file system, else compares the
/// device with that of the parent directory. Symbolic links are not followed.
///
/// @param path Path to inspect.
/// @return True for a mount point; false for anything else or a missing path.
/// @throws None.
[[nodiscard]] bool is_mount_point(const std::filesystem::path &path);
} // namespace alfs::runner
