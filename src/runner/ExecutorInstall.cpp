#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/BuildTreeKeeper.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HostResources.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Removes regular .la files from standard library directories except ImageMagick.
///
/// @param rootfs Target root filesystem whose libraries are pruned.
/// @return Number of removed Libtool archive files.
/// @throws std::runtime_error If a directory cannot be traversed or a file removed.
std::size_t remove_obsolete_libtool_archives(const std::filesystem::path &rootfs)
{
    std::size_t removed_count = 0;
    for (const std::filesystem::path &library_directory :
         {rootfs / "usr" / "lib", rootfs / "usr" / "local" / "lib"})
    {
        std::error_code status_error;
        const std::filesystem::file_status directory_status =
            std::filesystem::symlink_status(library_directory, status_error);
        if (status_error == std::errc::no_such_file_or_directory)
            continue;
        if (status_error)
            throw std::runtime_error("Unable to inspect library directory " +
                                     library_directory.string() + ": " + status_error.message());
        if (!std::filesystem::is_directory(directory_status))
            continue;

        std::filesystem::recursive_directory_iterator current(
            library_directory, std::filesystem::directory_options::none, status_error);
        if (status_error)
            throw std::runtime_error("Unable to traverse library directory " +
                                     library_directory.string() + ": " + status_error.message());
        const std::filesystem::recursive_directory_iterator end;
        while (current != end)
        {
            const std::filesystem::path entry_path = current->path();
            const std::filesystem::file_status entry_status = current->symlink_status(status_error);
            if (status_error)
                throw std::runtime_error("Unable to inspect library file " + entry_path.string() +
                                         ": " + status_error.message());

            if (std::filesystem::is_regular_file(entry_status) && entry_path.extension() == ".la" &&
                entry_path.string().find("ImageMagick") == std::string::npos)
            {
                std::filesystem::remove(entry_path, status_error);
                if (status_error)
                    throw std::runtime_error("Unable to remove obsolete Libtool archive " +
                                             entry_path.string() + ": " + status_error.message());
                ++removed_count;
            }

            current.increment(status_error);
            if (status_error)
                throw std::runtime_error("Unable to continue traversing library directory " +
                                         library_directory.string() + ": " +
                                         status_error.message());
        }
    }
    return removed_count;
}

/// @brief Removes the step-environment state file of a package on scope exit.
///
/// @details The file carries exported variables and functions from one
/// resume unit to the next. A failed package keeps it, so `--resume`, which
/// skips the units that already completed, still sees what they exported.
class ScopedEnvStateFile
{
public:
    /// @brief Takes charge of a package's environment state file.
    ///
    /// @param path Host-side path of the environment state file.
    /// @param fresh True when no unit is skipped: a file left by an earlier
    /// run is stale and removed. On a resume it is kept.
    /// @throws None.
    ScopedEnvStateFile(std::filesystem::path path, bool fresh)
        : path_(std::move(path))
    {
        if (fresh)
        {
            std::error_code error;
            std::filesystem::remove(path_, error);
        }
    }

    /// @brief Keeps the file for a later `--resume`.
    /// @throws None.
    void keep() noexcept { keep_ = true; }

    /// @brief Removes the environment state file unless keep() was called.
    ///
    /// @throws None.
    ~ScopedEnvStateFile()
    {
        if (keep_)
            return;
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    ScopedEnvStateFile(const ScopedEnvStateFile &) = delete;
    ScopedEnvStateFile &operator=(const ScopedEnvStateFile &) = delete;
    ScopedEnvStateFile(ScopedEnvStateFile &&) = delete;
    ScopedEnvStateFile &operator=(ScopedEnvStateFile &&) = delete;

private:
    std::filesystem::path path_;
    bool keep_ = false;
};

/// @brief Removes what a rebuilt package's previous install had but the new one lacks.
///
/// @details Runs after the new version is installed and its manifest is
/// computed, so a failed rebuild leaves the old version in place and a
/// rebuild of a tool the build itself needs (bash, make, gcc on a live
/// system) keeps working. Entries the new install wrote again keep the old
/// manifest's `preexisting` flag: the old files were the package's own, not
/// another package's. Paths of the new install and of other packages are
/// never removed.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory holding legacy manifests.
/// @param replaced Manifest of the previous install.
/// @param fresh Manifest of the new install; its `preexisting` flags are corrected.
/// @return Number of entries removed.
/// @throws std::runtime_error If a manifest cannot be read or a file cannot be removed.
std::size_t remove_replaced_files(const std::filesystem::path &rootfs,
                                  const std::filesystem::path &log_dir,
                                  const PackageManifest &replaced, PackageManifest &fresh)
{
    std::map<std::string, const TrackedFile *> old_entries;
    for (const TrackedFile &tracked : replaced.files)
        old_entries.emplace(tracked.path, &tracked);

    std::set<std::string> protected_paths;
    for (TrackedFile &tracked : fresh.files)
    {
        protected_paths.insert(tracked.path);
        const auto old_it = old_entries.find(tracked.path);
        if (old_it != old_entries.end() && old_it->second->type == tracked.type)
            tracked.preexisting = old_it->second->preexisting;
    }
    for (const auto &[other_id, other] : load_package_manifests(rootfs, log_dir))
    {
        if (other_id == replaced.node_id)
            continue;
        for (const TrackedFile &tracked : other.second.files)
            protected_paths.insert(tracked.path);
    }

    PackageManifest obsolete;
    obsolete.node_id = replaced.node_id;
    obsolete.node_hash = replaced.node_hash;
    for (const TrackedFile &tracked : replaced.files)
    {
        if (!protected_paths.contains(tracked.path))
            obsolete.files.push_back(tracked);
    }
    return obsolete.files.empty() ? 0
                                  : uninstall_package_manifest(obsolete, rootfs, protected_paths);
}

/// @brief Warns about files of a new manifest that another package installed before.
///
/// @param node_id Package just installed.
/// @param manifest Manifest of that package.
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory holding legacy manifests.
/// @throws std::runtime_error If a stored manifest cannot be read.
void warn_file_conflicts(const std::string &node_id, const PackageManifest &manifest,
                         const std::filesystem::path &rootfs, const std::filesystem::path &log_dir)
{
    std::unordered_map<std::string, std::string> existing_owners;
    for (const auto &[other_id, other] : load_package_manifests(rootfs, log_dir))
    {
        if (other_id == node_id)
        {
            continue;
        }
        for (const TrackedFile &other_file : other.second.files)
        {
            if (other_file.type == "file" || other_file.type == "symlink")
            {
                existing_owners[other_file.path] = other_id;
            }
        }
    }
    for (const TrackedFile &tracked : manifest.files)
    {
        if (tracked.type != "file" && tracked.type != "symlink")
        {
            continue;
        }
        if (tracked.type == "symlink" && (tracked.path == "/bin" || tracked.path == "/lib" ||
                                          tracked.path == "/lib64" || tracked.path == "/sbin"))
        {
            continue;
        }
        if (const auto owner = existing_owners.find(tracked.path); owner != existing_owners.end())
        {
            std::cerr << "[WARN] File conflict: " << tracked.path << " installed by " << node_id
                      << " overwrites file from " << owner->second << '\n';
        }
    }
}

/// @brief Resets the sandbox's overlay and build tree mounts when a package build ends.
struct SandboxMountReset
{
    explicit SandboxMountReset(NamespaceJail &sandbox)
        : jail(sandbox)
    {
    }
    SandboxMountReset(const SandboxMountReset &) = delete;
    SandboxMountReset &operator=(const SandboxMountReset &) = delete;
    SandboxMountReset(SandboxMountReset &&) = delete;
    SandboxMountReset &operator=(SandboxMountReset &&) = delete;
    NamespaceJail &jail;
    ~SandboxMountReset()
    {
        jail.set_overlay_mounts({});
        jail.set_build_tree_mount({});
        jail.set_network(false);
    }
};
} // namespace

/// @brief Builds and installs one node, tracking its files and recording the result.
/// @param run Evaluated node state.
/// @return False when a package command fails.
/// @throws std::runtime_error If a filesystem, tracking, or export operation fails.
bool Executor::PlanRun::install_node(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    run.rootfs_bytes_before =
        rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
    run.start = std::chrono::steady_clock::now();
    run.package_log_path = package_log_path(opts_.log_dir, node.node_id);
    {
        const std::ofstream package_log(run.package_log_path, std::ios::trunc);
        if (!package_log)
        {
            throw std::runtime_error("Unable to create package log " +
                                     run.package_log_path.string() + ".");
        }
    }
    emit_package_started(run);
    run.workdir = node.context == core::ExecContext::HostCrossUser
                      ? opts_.sources_dir
                      : std::filesystem::path("/sources");
    const std::filesystem::path previous_manifest_path =
        find_package_manifest(opts_.rootfs_dir, opts_.log_dir, node.node_id);
    // A full rebuild replaces the previous install: its files stay in place
    // until the new version is installed (see remove_replaced_files).
    std::optional<PackageManifest> replaced_manifest;
    if ((!run.has_resume_units || run.first_invalid_step == 0) && !previous_manifest_path.empty())
    {
        replaced_manifest = load_package_manifest(previous_manifest_path);
    }
    if (run.kernel_node)
    {
        stage_kernel_firmware(run, false);
    }

    // Whatever happens below, later sandbox runs use the plain rootfs.
    const SandboxMountReset sandbox_mount_reset{jail_};
    jail_.set_network(node.needs_network);
    if (node.needs_network)
    {
        std::cout << "[NET]  " << node.node_id
                  << ": network access for the build (the book requires an Internet connection)\n"
                  << std::flush;
        std::ofstream(run.package_log_path, std::ios::app)
            << "alfs-next: the build has network access (the book requires it)\n";
    }
    begin_file_tracking(run);
    try
    {
        prepare_source_tree(run);
    }
    catch (const std::exception &error)
    {
        // Like a failed command: the checkpoint says failed (not "building")
        // and the node gets a package_failed event, so resume and the
        // dashboard see where the build stopped.
        run.source_tree_error = error.what();
        std::ofstream(run.package_log_path, std::ios::app)
            << "[SOURCES] Failed preparing the source tree of " << node.node_id << ":\n"
            << run.source_tree_error << '\n';
        std::cerr << "[ERROR] Failed preparing the source tree of " << node.node_id << ": "
                  << run.source_tree_error << '\n';
        run.state["status"] = "failed";
        record_package_metrics(run);
        persist_node_state(run);
        return false;
    }

    const bool persist_environment = run.has_resume_units && node.steps.size() > 1;
    std::optional<ScopedEnvStateFile> env_state_cleanup_guard;
    if (persist_environment)
    {
        env_state_cleanup_guard.emplace(opts_.sources_dir /
                                            (".alfs-env-" + package_file_id(node.node_id) + ".sh"),
                                        run.first_invalid_step == 0);
    }
    const bool succeeded = run.has_resume_units ? run_resume_units(run, persist_environment)
                                                : run_package_session(run);
    if (!succeeded)
    {
        if (env_state_cleanup_guard)
            env_state_cleanup_guard->keep();
        return false;
    }

    const bool keep_tree = run.extracted_source_dir && keeps_build_tree(run);
    if (run.extracted_source_dir)
        record_build_tree_size(run);
    if (run.extracted_source_dir && !keep_tree)
        remove_source_tree(run);
    std::optional<PackageManifest> manifest = finish_file_tracking(run);
    if (keep_tree)
    {
        // After tracking: the kept tree is not part of the package's files.
        keep_source_tree(run, manifest);
    }
    if (manifest)
    {
        std::size_t replaced_removed = 0;
        if (replaced_manifest)
        {
            replaced_removed = remove_replaced_files(opts_.rootfs_dir, opts_.log_dir,
                                                     *replaced_manifest, *manifest);
        }
        store_manifest(run, *manifest, previous_manifest_path);
        if (replaced_removed > 0)
        {
            std::cout << "[CLEAN] Removed " << replaced_removed << " files the previous install of "
                      << node.node_id << " had and this one does not\n";
        }
        // The manifest is saved; the journal is no longer needed.
        if (run.overlay_staging)
        {
            run.overlay_staging->discard();
        }
    }
    else if (replaced_manifest)
    {
        std::cout << "[NOTE]  " << node.node_id
                  << ": file tracking is off, so files of the previous install were kept\n";
    }
    const auto elapsed_seconds = record_package_metrics(run);
    std::cout << "[OK]    " << node.node_id << " finished in " << elapsed_seconds << "s";
    // A checkpoint written by hand or by another version may hold anything here.
    if (const std::int64_t peak_kb = core::json_int64(run.state, "peak_rss_kb", -1); peak_kb >= 0)
        std::cout << " (peak memory " << format_memory_kb(peak_kb) << ")";
    std::cout << '\n';
    run.state["status"] = "completed";
    persist_node_state(run);
    detail::record_installed_package(opts_.rootfs_dir, installed_database_, plan_, run.effective(),
                                     run.node_hash, opts_.explicit_install_packages, false);
    return true;
}

/// @brief Tells whether the node's extracted tree is to be kept after the build.
/// @param run Node state.
/// @return True when the node has a source archive and `keep_build_trees` names it.
/// @throws None.
bool Executor::PlanRun::keeps_build_tree(const NodeRun &run) const
{
    return run.primary_archive != nullptr &&
           std::ranges::any_of(opts_.keep_build_trees, [&](const std::string &entry)
                               { return keep_entry_matches(entry, run.node); });
}

/// @brief Moves the built source tree to /usr/src and records repointed module links.
///
/// @details Kernel module `build`/`source` links that the package installed
/// are updated in its manifest too, so the manifest matches the target.
///
/// @param run Node state with the extracted tree.
/// @param manifest The package's manifest, when files are tracked.
/// @throws std::runtime_error If the tree cannot be moved or a link rewritten.
void Executor::PlanRun::keep_source_tree(const NodeRun &run,
                                         std::optional<PackageManifest> &manifest) const
{
    if (!run.extracted_source_dir)
        return; // Nothing was extracted (the caller checks this too).
    const KeptBuildTree kept =
        keep_build_tree(opts_.rootfs_dir, opts_.sources_dir, *run.extracted_source_dir);
    std::cout << "[KEEP]  " << run.node.node_id << " build tree kept as " << kept.target_path
              << '\n';
    for (const RelinkedSymlink &link : kept.relinked)
    {
        std::cout << "[KEEP]  " << link.path << " -> " << link.target << '\n';
        if (!manifest)
        {
            continue;
        }
        for (TrackedFile &tracked : manifest->files)
        {
            if (tracked.type == "symlink" && tracked.path == link.path)
            {
                tracked.symlink_target = link.target;
            }
        }
    }
}

/// @brief Starts capturing the files a chroot package installs.
///
/// @details Uses overlay layers when they work, otherwise a rootfs snapshot.
/// An interrupted overlay install is merged first; a resumed package keeps
/// the tracking method its earlier steps used.
///
/// @param run Node state; receives the overlay staging or the snapshot.
/// @throws std::runtime_error If overlays were requested but do not work.
void Executor::PlanRun::begin_file_tracking(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    if (!opts_.track_files || !detail::is_chroot_context(node.context))
    {
        return;
    }
    OverlayStaging staging(overlay_staging_directory(opts_.rootfs_dir, node.node_id),
                           opts_.rootfs_dir, overlay_submounts_);
    if (staging.merge_pending())
    {
        std::cout << "[MERGE] Finishing the interrupted install of " << node.node_id << '\n';
        (void)staging.merge();
    }
    // Resuming means completed units are being skipped, not merely that the
    // first unit comes after some unit-less steps.
    const bool resuming_inside_package =
        run.has_resume_units &&
        std::any_of(node.steps.begin(),
                    node.steps.begin() + static_cast<std::ptrdiff_t>(
                                             std::min(run.first_invalid_step, node.steps.size())),
                    [](const core::BuildStep &step) { return !step.resume_unit.empty(); });
    bool use_overlay = opts_.tracking_method != TrackingMethod::Snapshot &&
                       executor_.overlay_tracking_available(overlay_submounts_);
    if (use_overlay && resuming_inside_package && !staging.has_layers())
    {
        // Earlier steps wrote straight into the rootfs; stay consistent.
        std::cout << "[TRACK] " << node.node_id << " resumes a snapshot-tracked install\n";
        use_overlay = false;
    }
    if (use_overlay)
    {
        if (resuming_inside_package)
        {
            staging.ensure_layers();
        }
        else
        {
            staging.reset_layers();
        }
        jail_.set_overlay_mounts(staging.mounts());
        run.overlay_staging.emplace(std::move(staging));
        return;
    }
    // Captured writes of an overlay attempt cannot be continued without
    // overlays: start the package over.
    if (staging.has_layers() && resuming_inside_package)
    {
        std::cout << "[TRACK] " << node.node_id
                  << " restarts: its earlier steps were captured in an overlay\n";
        run.first_invalid_step = 0;
    }
    staging.discard();
    run.before_snapshot =
        take_rootfs_snapshot(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
}

/// @brief Merges captured overlay writes, cleans up `.la` files, and computes the manifest.
/// @param run Node state with the active tracking method.
/// @return Manifest of the installed files, or none when tracking is off.
/// @throws std::runtime_error If merging or scanning the rootfs fails.
std::optional<PackageManifest> Executor::PlanRun::finish_file_tracking(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    std::vector<MergedEntry> merged_entries;
    if (run.overlay_staging)
    {
        // Move the captured writes into the rootfs; exactly these paths
        // belong to the package.
        jail_.set_overlay_mounts({});
        merged_entries = run.overlay_staging->merge();
        if (run.overlay_staging->removed_count() > 0)
        {
            std::cout << "[MERGE] " << node.node_id << " removed "
                      << run.overlay_staging->removed_count() << " existing entries\n";
        }
    }
    if (opts_.del_la_files && detail::is_chroot_context(node.context))
    {
        (void)remove_obsolete_libtool_archives(opts_.rootfs_dir);
    }
    const std::filesystem::path ownership_log = opts_.target_mode == TargetMode::Live
                                                    ? std::filesystem::path{}
                                                    : opts_.log_dir / "ownership-map.tsv";
    if (run.overlay_staging)
    {
        std::vector<std::pair<std::string, bool>> paths;
        paths.reserve(merged_entries.size());
        for (const MergedEntry &entry : merged_entries)
        {
            paths.emplace_back(entry.path, entry.preexisting);
        }
        return compute_manifest_for_paths(
            node.node_id, run.node_hash, opts_.rootfs_dir, paths, ownership_log,
            {"/proc", "/sys", "/dev", "/run", "/tmp", "/sources", "/var/lib/alfs"});
    }
    if (run.before_snapshot)
    {
        const RootfsSnapshot after_snapshot =
            take_rootfs_snapshot(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
        return compute_package_manifest(node.node_id, run.node_hash, opts_.rootfs_dir,
                                        *run.before_snapshot, after_snapshot, ownership_log);
    }
    return std::nullopt;
}

/// @brief Saves a package manifest and exports the binary package when enabled.
///
/// @param run Node state.
/// @param manifest Manifest of the installed files.
/// @param previous_manifest_path Earlier (possibly legacy) manifest location, removed when moved.
/// @throws std::runtime_error If the manifest or package cannot be written.
void Executor::PlanRun::store_manifest(const NodeRun &run, const PackageManifest &manifest,
                                       const std::filesystem::path &previous_manifest_path) const
{
    warn_file_conflicts(run.node.node_id, manifest, opts_.rootfs_dir, opts_.log_dir);
    // Manifests live in the target (<rootfs>/var/lib/alfs/manifests).
    const std::filesystem::path manifest_path =
        package_manifest_path(opts_.rootfs_dir, run.node.node_id);
    save_package_manifest(manifest, manifest_path, opts_.rootfs_dir);
    if (previous_manifest_path != manifest_path && !previous_manifest_path.empty())
    {
        std::error_code legacy_error;
        std::filesystem::remove(previous_manifest_path, legacy_error);
    }
    if (opts_.package_format == PackageFormat::None || manifest.files.empty())
    {
        return;
    }
    PackageExportOptions export_options;
    export_options.format = opts_.package_format;
    export_options.output_dir = opts_.package_dir;
    export_options.target_arch = plan_.target_arch;
    export_options.distro_name = plan_.distro_name;
    const std::filesystem::path package_path =
        export_binary_package(run.node, manifest, opts_.rootfs_dir, export_options);
    std::cout << "[PKG]   Exported " << package_path.filename().string() << '\n';
}

/// @brief Stores the node's peak memory in its state and appends it to the package log.
///
/// @details An earlier value of a resumed node is kept when it is larger, because the
/// steps that ran before the resume are not run again.
///
/// @param run Node state; its `peak_rss_kb` comes from the sandbox runs.
/// @throws None.
void Executor::PlanRun::record_peak_memory(NodeRun &run)
{
    const std::int64_t previous = core::json_int64(run.state, "peak_rss_kb");
    const std::int64_t peak = std::max(previous, run.peak_rss_kb);
    if (peak <= 0)
    {
        return;
    }
    run.state["peak_rss_kb"] = peak;
    if (!run.package_log_path.empty())
    {
        std::ofstream log(run.package_log_path, std::ios::app);
        log << "alfs-next: peak memory (largest process) " << format_memory_kb(peak) << '\n';
    }
}

/// @brief Records package duration and signed rootfs disk change in the node state.
/// @param run Node state with the start time and initial disk usage.
/// @return Elapsed package duration in whole seconds.
/// @throws std::runtime_error If rootfs traversal fails.
std::int64_t Executor::PlanRun::record_package_metrics(NodeRun &run) const
{
    const auto elapsed_seconds = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - run.start)
                                     .count();
    const std::uintmax_t rootfs_bytes_after =
        rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
    run.rootfs_bytes_after = rootfs_bytes_after;
    const auto disk_delta_mb =
        static_cast<double>((static_cast<long double>(rootfs_bytes_after) -
                             static_cast<long double>(run.rootfs_bytes_before)) /
                            (1024.0L * 1024.0L));
    run.state["elapsed_seconds"] = static_cast<std::int64_t>(elapsed_seconds);
    run.state["disk_delta_mb"] = disk_delta_mb;
    record_peak_memory(run);
    return static_cast<std::int64_t>(elapsed_seconds);
}

} // namespace alfs::runner
