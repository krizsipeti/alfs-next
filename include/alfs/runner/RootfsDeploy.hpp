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
    /// @brief Build logs directory holding `ownership-map.tsv`.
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
/// containing it, a missing target, and (without @ref DeployOptions::force) a
/// non-empty target that holds no system (`etc/passwd` or alfs-next's
/// installed database).
///
/// @param options Deployment settings.
/// @throws std::runtime_error With the reason when the target is refused.
void check_deploy_target(const DeployOptions &options);

/// @brief Copies a staged rootfs onto its target, writing only what changed.
///
/// @details Walks the rootfs in sorted path order, so a slow USB stick or
/// disk gets sequential writes. A regular file whose size and modification
/// time match the target's is not written again; only its owner and mode are
/// corrected. Changed files are written to a temporary file next to the
/// target and renamed over it, so an interrupted run never leaves a half
/// written file. Hard links stay hard links; symbolic links are recreated;
/// directories get their mode, owner, and time after their contents. The
/// filesystem is flushed (`syncfs`) at the end.
///
/// @param options Deployment settings (check_deploy_target is applied first).
/// @return Counts of the changes.
/// @throws std::runtime_error If the target is refused or a file cannot be read or written.
[[nodiscard]] DeployResult deploy_rootfs(const DeployOptions &options);
} // namespace alfs::runner
