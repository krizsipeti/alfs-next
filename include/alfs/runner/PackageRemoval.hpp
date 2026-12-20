#pragma once

#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Durable updates performed while removing one installed package.
enum class RemovalUpdate
{
    JournalCreated,
    FilesRemoved,
    ManifestRemoved,
    InstalledDatabaseUpdated,
    CheckpointUpdated,
    JournalRemoved
};

/// @brief Controls how installed packages are removed from a target rootfs.
struct RemovalOptions
{
    /// @brief Target root filesystem containing `/var/lib/alfs/installed.json`.
    std::filesystem::path rootfs_dir = "/mnt/lfs";
    /// @brief Build log directory holding `manifests/` and `build-state.json`.
    std::filesystem::path log_dir = "./logs";
    /// @brief Also remove installed packages that depend on the requested ones.
    bool recursive = false;
    /// @brief Also remove implicitly installed dependencies nothing needs anymore.
    bool autoremove = false;
    /// @brief Ignore reverse dependencies, missing manifests, and base-system guards.
    bool force = false;
    /// @brief Only report what would be removed.
    bool dry_run = false;
    /// @brief Optional fault-injection hook called after each durable state update.
    ///
    /// @details This is a test seam: throwing simulates interruption at that update. Production
    /// callers should leave it empty.
    std::function<void(RemovalUpdate)> after_update_for_testing;
};

/// @brief Describes a validated removal before anything is touched.
struct RemovalPlan
{
    /// @brief Packages to remove, dependents before their dependencies.
    std::vector<std::string> packages;
    /// @brief Dependents added because `recursive` was requested.
    std::vector<std::string> cascaded;
    /// @brief Unneeded implicit dependencies added because `autoremove` was requested.
    std::vector<std::string> orphans;
    /// @brief Installed packages that still need a package of the removal set.
    std::map<std::string, std::vector<std::string>> blockers;
    /// @brief Packages in the removal set without a file manifest.
    std::vector<std::string> missing_manifests;
    /// @brief Non-fatal notes for the user.
    std::vector<std::string> warnings;
};

/// @brief Summarizes an executed removal.
struct RemovalResult
{
    /// @brief Packages whose files and records were removed, in order.
    std::vector<std::string> removed;
    /// @brief Total filesystem entries deleted from the rootfs.
    std::size_t entries_removed = 0;
};

/// @brief Validates a removal request and computes the complete removal set.
///
/// @details Requested packages must be recorded in the installed database.
/// Unless `force` is set, LFS/MLFS base packages are refused, packages
/// without a file manifest are refused, and the removal is refused while
/// other installed packages (build-time or runtime) still depend on a
/// package being removed; with `recursive`, those dependents are added to
/// the removal set instead. With `autoremove`, implicitly installed
/// non-base packages that nothing else needs any longer are added too.
///
/// @param database Installed package database of the target.
/// @param requested Fully qualified package node IDs to remove.
/// @param options Removal settings.
/// @return Validated removal plan; `blockers` is empty unless `force` is set.
/// @throws std::runtime_error If the request cannot be satisfied safely.
[[nodiscard]] RemovalPlan plan_package_removal(const InstalledDatabase &database,
                                               const std::vector<std::string> &requested,
                                               const RemovalOptions &options);

/// @brief Completes an interrupted package-removal transaction, if one is pending.
///
/// @details Removal writes a durable marker in the target before deleting package files. This
/// function replays the remaining updates idempotently, including removal from the installed
/// database and build checkpoint. The caller must hold the target's exclusive lock. The log
/// directory must be the same one used by the interrupted removal.
///
/// @param rootfs_dir Target root filesystem containing the pending-removal marker.
/// @param log_dir Build log directory containing the checkpoint and any legacy manifests.
/// @return The node ID recovered, or no value when there was no pending removal.
/// @throws std::runtime_error If the marker or any state being recovered is invalid or unwritable.
[[nodiscard]] std::optional<std::string>
recover_pending_package_removal(const std::filesystem::path &rootfs_dir,
                                const std::filesystem::path &log_dir);

/// @brief Removes the planned packages' files, manifests, and records.
///
/// @details Files still listed by another remaining manifest, files the
/// package only modified, and files changed after installation are kept.
/// Each package removal is protected by a durable journal in the target's
/// alfs state directory. Recovery replays file, manifest, installed-database,
/// and checkpoint updates idempotently before a later build can load its
/// resume state. With `dry_run` nothing is changed.
///
/// @param plan Plan returned by plan_package_removal().
/// @param options Removal settings.
/// @return Summary of removed packages and filesystem entries.
/// @throws std::runtime_error If the journal, a manifest, the database, or the checkpoint
///         cannot be read or written, or a manifest path escapes the rootfs.
RemovalResult execute_package_removal(const RemovalPlan &plan, const RemovalOptions &options);
} // namespace alfs::runner
