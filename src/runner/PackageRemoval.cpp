#include "alfs/runner/PackageRemoval.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Tells whether an installed record belongs to the LFS/MLFS base.
///
/// @param record Installed package record.
/// @return True for base-system packages.
/// @throws None.
bool is_base_record(const InstalledPackageRecord &record)
{
    return record.book == "lfs" || record.book == "mlfs" || record.node_id.starts_with("lfs:") ||
           record.node_id.starts_with("mlfs:");
}

/// @brief Tells whether one record needs another package.
///
/// @param record Potential dependent.
/// @param dependency Fully qualified dependency node ID.
/// @return True when @p dependency is a recorded build or runtime dependency.
/// @throws None.
bool record_needs(const InstalledPackageRecord &record, const std::string &dependency)
{
    return std::ranges::find(record.dependencies, dependency) != record.dependencies.end() ||
           std::ranges::find(record.runtime_dependencies, dependency) !=
               record.runtime_dependencies.end();
}

/// @brief Removes a package entry from the resume checkpoint, if present.
///
/// @details A checkpoint that is not valid JSON (one edited by hand) stops the removal with an
/// error naming the file: the pending removal journal stays, and the next `build`, `add`, or
/// `remove` finishes the removal once the file can be read.
///
/// @param log_dir Build log directory containing build-state.json.
/// @param node_id Package to forget.
/// @throws std::runtime_error If the checkpoint cannot be read, is not valid JSON, or cannot be
///         rewritten.
void forget_checkpoint_entry(const std::filesystem::path &log_dir, const std::string &node_id)
{
    const std::filesystem::path checkpoint = log_dir / "build-state.json";
    if (!std::filesystem::exists(checkpoint))
        return;
    nlohmann::json state;
    {
        std::ifstream input(checkpoint);
        if (!input)
            throw std::runtime_error("Cannot read build checkpoint: " + checkpoint.string());
        try
        {
            input >> state;
        }
        catch (const nlohmann::json::exception &error)
        {
            throw std::runtime_error("Invalid build checkpoint " + checkpoint.string() + ": " +
                                     error.what() + ". The removal of " + node_id +
                                     " finishes when the next build, add, or remove can read "
                                     "it; repair the file first.");
        }
    }
    if (!state.is_object() || !state.contains("packages") || !state["packages"].is_object())
        return;
    state["packages"].erase(node_id);

    // Rewrite even when the entry is already absent: a previous rename may have succeeded while
    // its directory fsync failed. Replaying the atomic write makes that deletion durable.
    core::write_file_atomically(checkpoint, state.dump(2) + '\n');
}

/// @brief Name of the single in-flight package-removal journal under the target state directory.
constexpr std::string_view kPendingRemovalFilename = "pending-removal.json";

/// @brief Versioned identity and checkpoint location of an interrupted removal.
struct PendingRemoval
{
    std::string node_id;
    std::filesystem::path log_dir;
};

/// @brief Returns the target-resident path of the pending removal journal.
/// @param rootfs Target root filesystem.
/// @return `<rootfs>/var/lib/alfs/pending-removal.json`.
/// @throws None.
std::filesystem::path pending_removal_path(const std::filesystem::path &rootfs)
{
    return rootfs / "var" / "lib" / "alfs" / std::string(kPendingRemovalFilename);
}

/// @brief Resolves a log directory to the stable absolute form stored in the journal.
/// @param log_dir Build log directory.
/// @return Absolute, lexically normalized path.
/// @throws std::filesystem::filesystem_error If the absolute path cannot be resolved.
std::filesystem::path normalize_log_directory(const std::filesystem::path &log_dir)
{
    return std::filesystem::absolute(log_dir).lexically_normal();
}

/// @brief Flushes a directory after changing one of its entries.
/// @param descriptor Open directory descriptor.
/// @param path Display path used in an error message.
/// @throws std::runtime_error If syncing the directory fails.
void sync_directory(int descriptor, const std::filesystem::path &path)
{
    int result = 0;
    do
    {
        result = ::fsync(descriptor);
    } while (result != 0 && errno == EINTR);
    if (result != 0)
        throw std::runtime_error("Unable to sync directory " + path.string() + ": " +
                                 core::errno_text(errno));
}

/// @brief Unlinks one entry without following it and makes the directory update durable.
/// @param directory Open parent directory descriptor.
/// @param name Basename of the entry.
/// @param display_path Path to include in errors.
/// @return True when an entry was removed.
/// @throws std::runtime_error If unlinking or syncing the parent fails.
bool unlink_entry_durably(int directory, const std::string &name,
                          const std::filesystem::path &display_path)
{
    if (::unlinkat(directory, name.c_str(), 0) != 0)
    {
        const int error = errno;
        if (error == ENOENT)
        {
            // A prior replay may have unlinked this entry but failed while syncing its parent.
            sync_directory(directory, display_path.parent_path());
            return false;
        }
        throw std::runtime_error("Unable to delete " + display_path.string() + ": " +
                                 core::errno_text(error));
    }
    sync_directory(directory, display_path.parent_path());
    return true;
}

/// @brief Reads and validates the target's pending removal journal without following links.
/// @param rootfs Target root filesystem.
/// @return The pending transaction, or no value when no marker exists.
/// @throws std::runtime_error If the marker is not a readable regular JSON journal.
std::optional<PendingRemoval> read_pending_removal(const std::filesystem::path &rootfs)
{
    const core::FileDescriptor state_directory =
        core::open_directory_in_root(rootfs, "var/lib/alfs", false);
    if (!state_directory)
        return std::nullopt;

    const std::filesystem::path path = pending_removal_path(rootfs);
    const std::string filename(kPendingRemovalFilename);
    struct stat info{};
    if (::fstatat(state_directory.get(), filename.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        const int error = errno;
        if (error == ENOENT)
            return std::nullopt;
        throw std::runtime_error("Unable to inspect pending package-removal journal " +
                                 path.string() + ": " + core::errno_text(error));
    }
    if (!S_ISREG(info.st_mode))
        throw std::runtime_error("Pending package-removal journal is not a regular file: " +
                                 path.string());

    const std::optional<std::string> contents = core::read_regular_file(path, rootfs);
    if (!contents)
        throw std::runtime_error("Cannot read pending package-removal journal: " + path.string());

    PendingRemoval pending;
    try
    {
        const nlohmann::json journal = nlohmann::json::parse(*contents);
        if (!journal.is_object() || journal.at("version").get<int>() != 1)
            throw std::runtime_error("Unsupported journal format.");
        pending.node_id = journal.at("node_id").get<std::string>();
        pending.log_dir = journal.at("log_dir").get<std::string>();
    }
    catch (const std::exception &error)
    {
        throw std::runtime_error("Invalid pending package-removal journal " + path.string() + ": " +
                                 error.what());
    }
    if (pending.node_id.empty() || pending.node_id.find('\0') != std::string::npos ||
        pending.log_dir.empty() || pending.log_dir.string().find('\0') != std::string::npos ||
        !pending.log_dir.is_absolute() || pending.log_dir.lexically_normal() != pending.log_dir)
        throw std::runtime_error("Pending package-removal journal contains invalid paths or IDs: " +
                                 path.string());
    return pending;
}

/// @brief Writes the durable marker before changing any package files or state.
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory whose checkpoint must be invalidated.
/// @param node_id Package node being removed.
/// @throws std::runtime_error If another marker exists or the journal cannot be created.
void create_pending_removal(const std::filesystem::path &rootfs,
                            const std::filesystem::path &log_dir, const std::string &node_id)
{
    const std::filesystem::path normalized_logs = normalize_log_directory(log_dir);
    const nlohmann::json journal = {
        {"version", 1}, {"node_id", node_id}, {"log_dir", normalized_logs.string()}};
    const std::filesystem::path path = pending_removal_path(rootfs);
    if (!core::create_file_exclusively(path, journal.dump(2) + '\n', rootfs))
        throw std::runtime_error("A package-removal journal already exists at " + path.string() +
                                 "; recover the pending removal before starting another.");
}

/// @brief Removes the durable marker after all package and checkpoint updates are complete.
/// @param rootfs Target root filesystem.
/// @throws std::runtime_error If the marker cannot be removed or synced.
void remove_pending_removal(const std::filesystem::path &rootfs)
{
    const std::filesystem::path path = pending_removal_path(rootfs);
    const core::FileDescriptor state_directory =
        core::open_directory_in_root(rootfs, "var/lib/alfs", false);
    if (!state_directory)
        return;
    (void)unlink_entry_durably(state_directory.get(), std::string(kPendingRemovalFilename), path);
}

/// @brief Removes a manifest file and durably syncs its containing directory.
/// @param manifest_path Manifest selected for the package.
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory for legacy manifests.
/// @param node_id Package node whose manifest is removed.
/// @throws std::runtime_error If the manifest location cannot be safely resolved or unlinked.
void remove_manifest_file(const std::filesystem::path &manifest_path,
                          const std::filesystem::path &rootfs, const std::filesystem::path &log_dir,
                          const std::string &node_id)
{
    if (manifest_path.empty())
    {
        const core::FileDescriptor store_directory =
            core::open_directory_in_root(rootfs, "var/lib/alfs/manifests", false);
        if (store_directory)
            sync_directory(store_directory.get(), manifest_store_directory(rootfs));
        const core::FileDescriptor legacy_directory =
            core::open_directory_in_root(log_dir, "manifests", false);
        if (legacy_directory)
            sync_directory(legacy_directory.get(), log_dir / "manifests");
        return;
    }

    core::FileDescriptor directory;
    if (manifest_path == package_manifest_path(rootfs, node_id))
    {
        directory = core::open_directory_in_root(rootfs, "var/lib/alfs/manifests", false);
    }
    else if (manifest_path == legacy_package_manifest_path(log_dir, node_id))
    {
        directory = core::open_directory_in_root(log_dir, "manifests", false);
    }
    else
    {
        throw std::runtime_error("Unexpected manifest path for " + node_id + ": " +
                                 manifest_path.string());
    }
    if (!directory)
        throw std::runtime_error("Unable to open manifest directory for " + node_id + ": " +
                                 manifest_path.parent_path().string());
    (void)unlink_entry_durably(directory.get(), manifest_path.filename().string(), manifest_path);
}

/// @brief Deletes package files and manifest, notifying the selected failpoint after each step.
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory.
/// @param node_id Package node being removed.
/// @param after_update Test hook invoked after each completed update.
/// @return Number of installed filesystem entries removed.
/// @throws std::runtime_error If a manifest cannot be read or a tracked path cannot be removed.
std::size_t remove_package_files(const std::filesystem::path &rootfs,
                                 const std::filesystem::path &log_dir, const std::string &node_id,
                                 const std::function<void(RemovalUpdate)> &after_update)
{
    const std::filesystem::path manifest_path = find_package_manifest(rootfs, log_dir, node_id);
    std::size_t removed_entries = 0;
    if (!manifest_path.empty())
    {
        const PackageManifest manifest = load_package_manifest(manifest_path);
        std::set<std::string> protected_paths;
        for (const auto &[other_id, other] : load_package_manifests(rootfs, log_dir))
        {
            if (other_id == node_id)
                continue;
            for (const TrackedFile &tracked : other.second.files)
                protected_paths.insert(tracked.path);
        }
        removed_entries = uninstall_package_manifest(manifest, rootfs, protected_paths, true);
    }
    if (after_update)
        after_update(RemovalUpdate::FilesRemoved);

    remove_manifest_file(manifest_path, rootfs, log_dir, node_id);
    if (after_update)
        after_update(RemovalUpdate::ManifestRemoved);
    return removed_entries;
}

/// @brief Removes a package's database entry if it has not already been removed.
/// @param rootfs Target root filesystem.
/// @param node_id Package node being removed.
/// @throws std::runtime_error If the installed database cannot be read or written.
void remove_installed_record(const std::filesystem::path &rootfs, const std::string &node_id)
{
    InstalledDatabase database = load_installed_database(rootfs);
    database.packages.erase(node_id);
    // Always persist the absence, including during replay when a prior atomic rename may have
    // succeeded even though syncing the state directory failed.
    save_installed_database(rootfs, database);
}

/// @brief Completes all steps of a pending removal; each step is safe to repeat.
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory from the journal.
/// @param node_id Package node being removed.
/// @param after_update Test hook invoked after each completed update.
/// @return Number of filesystem entries removed in this replay.
/// @throws std::runtime_error If any package or state update fails.
std::size_t finish_pending_removal(const std::filesystem::path &rootfs,
                                   const std::filesystem::path &log_dir, const std::string &node_id,
                                   const std::function<void(RemovalUpdate)> &after_update)
{
    const std::size_t removed_entries =
        remove_package_files(rootfs, log_dir, node_id, after_update);
    remove_installed_record(rootfs, node_id);
    if (after_update)
        after_update(RemovalUpdate::InstalledDatabaseUpdated);
    forget_checkpoint_entry(log_dir, node_id);
    if (after_update)
        after_update(RemovalUpdate::CheckpointUpdated);
    remove_pending_removal(rootfs);
    if (after_update)
        after_update(RemovalUpdate::JournalRemoved);
    return removed_entries;
}

/// @brief Invokes the optional post-update test hook.
/// @param options Removal options.
/// @param update Update that has completed durably.
/// @throws Any exception thrown by the test hook.
void inject_failure_after(const RemovalOptions &options, RemovalUpdate update)
{
    if (options.after_update_for_testing)
        options.after_update_for_testing(update);
}

/// @brief Checks the requested packages and starts the removal set with them.
/// @param database Installed packages.
/// @param requested Node IDs to remove.
/// @param options Rootfs, named in the error, and `force`.
/// @return The requested node IDs.
/// @throws std::runtime_error If a package is not installed, or is a base-system package and
///         `force` is not set.
std::set<std::string> requested_removal(const InstalledDatabase &database,
                                        const std::vector<std::string> &requested,
                                        const RemovalOptions &options)
{
    std::set<std::string> removal;
    for (const std::string &node_id : requested)
    {
        const auto record = database.packages.find(node_id);
        if (record == database.packages.end())
            throw std::runtime_error("Package " + node_id + " is not recorded as installed in " +
                                     installed_db_path(options.rootfs_dir).string() + ".");
        if (is_base_record(record->second) && !options.force)
            throw std::runtime_error("Refusing to remove base-system package " + node_id +
                                     "; pass --force if you really mean it.");
        removal.insert(node_id);
    }
    return removal;
}

/// @brief Adds the installed packages that need a package of the removal set to the set
/// (`recursive`; base-system packages only with `force`), or records them as blockers.
/// @details Blockers found before the set last grew are dropped.
/// @param database Installed packages.
/// @param options `recursive` and `force`.
/// @param removal Removal set; grows.
/// @param plan Receives `cascaded` and `blockers`.
/// @throws std::bad_alloc If the lists cannot grow.
void add_reverse_dependencies(const InstalledDatabase &database, const RemovalOptions &options,
                              std::set<std::string> &removal, RemovalPlan &plan)
{
    for (bool grew = true; grew;)
    {
        grew = false;
        for (const auto &[node_id, record] : database.packages)
        {
            if (removal.contains(node_id))
                continue;
            for (const std::string &target :
                 std::vector<std::string>(removal.begin(), removal.end()))
            {
                if (!record_needs(record, target))
                    continue;
                if (options.recursive && (!is_base_record(record) || options.force))
                {
                    removal.insert(node_id);
                    plan.cascaded.push_back(node_id);
                    grew = true;
                    break;
                }
                auto &dependents = plan.blockers[target];
                if (std::ranges::find(dependents, node_id) == dependents.end())
                    dependents.push_back(node_id);
            }
        }
        if (grew)
            plan.blockers.clear();
    }
}

/// @brief Refuses a removal that other installed packages still need, unless `force` is set.
/// @param plan Plan with its blockers.
/// @param options `force`.
/// @throws std::runtime_error Listing the blockers, when there are any and `force` is not set.
void require_no_blockers(const RemovalPlan &plan, const RemovalOptions &options)
{
    if (!plan.blockers.empty() && !options.force)
    {
        std::string message = "Other installed packages still need the packages to remove:";
        for (const auto &[target, dependents] : plan.blockers)
        {
            message += "\n  " + target + " <- ";
            for (std::size_t index = 0; index < dependents.size(); ++index)
                message += (index != 0 ? ", " : "") + dependents[index];
        }
        message += "\nRemove them too (--recursive) or override the check (--force).";
        throw std::runtime_error(message);
    }
}

/// @brief Adds the implicitly installed packages that no package left installed needs and a
/// package of the removal set used.
/// @param database Installed packages, with complete dependency records.
/// @param removal Removal set; grows.
/// @param plan Receives `orphans`.
/// @throws std::bad_alloc If the lists cannot grow.
void add_orphans(const InstalledDatabase &database, std::set<std::string> &removal,
                 RemovalPlan &plan)
{
    for (bool grew = true; grew;)
    {
        grew = false;
        for (const auto &[candidate_id, candidate] : database.packages)
        {
            if (removal.contains(candidate_id) || candidate.explicit_install ||
                is_base_record(candidate))
                continue;
            const bool needed =
                std::ranges::any_of(database.packages,
                                    [&](const auto &entry)
                                    {
                                        return entry.first != candidate_id &&
                                               !removal.contains(entry.first) &&
                                               record_needs(entry.second, candidate_id);
                                    });
            // Only treat it as an orphan when a removed package used it.
            const bool used_by_removed = std::ranges::any_of(
                removal, [&](const std::string &removed)
                { return record_needs(database.packages.at(removed), candidate_id); });
            if (!needed && used_by_removed)
            {
                removal.insert(candidate_id);
                plan.orphans.push_back(candidate_id);
                grew = true;
            }
        }
    }
}

/// @brief Orders the removal set into `plan.packages`.
/// @details A package is removed only after every package in the set that depends on it, so
/// a failure never leaves a dependent without its dependency; a dependency cycle is broken
/// at its first package in name order.
/// @param database Installed packages.
/// @param removal Removal set.
/// @param plan Receives `packages`.
/// @throws std::bad_alloc If the lists cannot grow.
void order_removal(const InstalledDatabase &database, const std::set<std::string> &removal,
                   RemovalPlan &plan)
{
    std::set<std::string> pending = removal;
    while (!pending.empty())
    {
        std::vector<std::string> ready;
        for (const std::string &node_id : pending)
        {
            const bool has_pending_dependent = std::ranges::any_of(
                pending, [&](const std::string &other)
                { return other != node_id && record_needs(database.packages.at(other), node_id); });
            if (!has_pending_dependent)
                ready.push_back(node_id);
        }
        if (ready.empty())
            ready.push_back(*pending.begin()); // dependency cycle: break it
        for (const std::string &node_id : ready)
        {
            plan.packages.push_back(node_id);
            pending.erase(node_id);
        }
    }
}

/// @brief Records the packages that have no file manifest, and refuses them unless `force`
/// is set.
/// @param options Rootfs, log directory, and `force`.
/// @param plan Plan whose packages are checked; receives `missing_manifests`.
/// @throws std::runtime_error Listing the packages, when there are any and `force` is not set.
void record_missing_manifests(const RemovalOptions &options, RemovalPlan &plan)
{
    for (const std::string &node_id : plan.packages)
    {
        if (find_package_manifest(options.rootfs_dir, options.log_dir, node_id).empty())
            plan.missing_manifests.push_back(node_id);
    }
    if (!plan.missing_manifests.empty() && !options.force)
    {
        std::string message = "No file manifest was recorded for (was file tracking disabled?):";
        for (const std::string &node_id : plan.missing_manifests)
            message += " " + node_id;
        message += "\nPass --force to drop only their database records.";
        throw std::runtime_error(message);
    }
}
} // namespace

RemovalPlan plan_package_removal(const InstalledDatabase &database,
                                 const std::vector<std::string> &requested,
                                 const RemovalOptions &options)
{
    RemovalPlan plan;
    if (requested.empty())
        throw std::runtime_error("No packages were given to remove.");

    std::set<std::string> removal = requested_removal(database, requested, options);

    const bool legacy_records = std::ranges::any_of(
        database.packages, [](const auto &entry) { return !entry.second.dependencies_recorded; });
    if (legacy_records)
        plan.warnings.emplace_back("Some installed records predate dependency tracking; reverse "
                                   "dependencies of those packages cannot be checked.");

    // Reverse dependencies: add them (recursive) or report them as blockers.
    add_reverse_dependencies(database, options, removal, plan);
    require_no_blockers(plan, options);

    // Orphaned implicit dependencies.
    if (options.autoremove)
    {
        if (legacy_records)
        {
            plan.warnings.emplace_back(
                "--autoremove skipped: dependency information is incomplete.");
        }
        else
            add_orphans(database, removal, plan);
    }

    order_removal(database, removal, plan);
    record_missing_manifests(options, plan);
    return plan;
}

std::optional<std::string> recover_pending_package_removal(const std::filesystem::path &rootfs_dir,
                                                           const std::filesystem::path &log_dir)
{
    const std::optional<PendingRemoval> pending = read_pending_removal(rootfs_dir);
    if (!pending)
        return std::nullopt;

    const std::filesystem::path requested_logs = normalize_log_directory(log_dir);
    if (pending->log_dir != requested_logs)
    {
        throw std::runtime_error(
            "A package removal is pending for log directory " + pending->log_dir.string() +
            "; rerun with that same --logs path before using " + requested_logs.string() + ".");
    }

    const std::function<void(RemovalUpdate)> no_hook;
    (void)finish_pending_removal(rootfs_dir, pending->log_dir, pending->node_id, no_hook);
    return pending->node_id;
}

RemovalResult execute_package_removal(const RemovalPlan &plan, const RemovalOptions &options)
{
    RemovalResult result;
    std::optional<std::string> recovered;
    if (!options.dry_run)
    {
        recovered = recover_pending_package_removal(options.rootfs_dir, options.log_dir);
        (void)migrate_legacy_manifests(options.rootfs_dir, options.log_dir);
    }

    for (const std::string &node_id : plan.packages)
    {
        const std::filesystem::path manifest_path =
            find_package_manifest(options.rootfs_dir, options.log_dir, node_id);
        if (options.dry_run)
        {
            if (!manifest_path.empty())
            {
                const PackageManifest manifest = load_package_manifest(manifest_path);
                std::cout << "[DRY-RUN REMOVE] " << node_id << " (" << manifest.files.size()
                          << " tracked entries)\n";
            }
            else
            {
                std::cout << "[DRY-RUN REMOVE] " << node_id
                          << " (no manifest; database record only)\n";
            }
            result.removed.push_back(node_id);
            continue;
        }

        if (recovered && node_id == *recovered)
        {
            result.removed.push_back(node_id);
            std::cout << "[REMOVE] " << node_id << " (pending removal recovered)\n";
            continue;
        }

        create_pending_removal(options.rootfs_dir, options.log_dir, node_id);
        inject_failure_after(options, RemovalUpdate::JournalCreated);
        const auto after_update = [&options](RemovalUpdate update)
        {
            inject_failure_after(options, update);
        };
        const std::size_t removed_entries =
            finish_pending_removal(options.rootfs_dir, options.log_dir, node_id, after_update);
        result.entries_removed += removed_entries;
        result.removed.push_back(node_id);
        std::cout << "[REMOVE] " << node_id << " (" << removed_entries << " entries removed)\n";
    }
    return result;
}
} // namespace alfs::runner
