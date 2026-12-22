#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/BuildTreeKeeper.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HostResources.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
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

#include <fcntl.h>
#include <sys/stat.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Removes regular .la files from standard library directories except ImageMagick.
///
/// @details Every lookup and removal is root-confined and descriptor-relative:
/// a symbolic link a package planted on the way (usr/local -> /, for one) is
/// resolved inside the target, so no host directory is walked or deleted.
///
/// @param rootfs Target root filesystem whose libraries are pruned.
/// @return Number of removed Libtool archive files.
/// @throws std::runtime_error If a directory cannot be traversed or a file removed.
std::size_t remove_obsolete_libtool_archives(const std::filesystem::path &rootfs)
{
    std::size_t removed_count = 0;
    for (const std::filesystem::path &library_directory :
         {std::filesystem::path("usr") / "lib", std::filesystem::path("usr") / "local" / "lib"})
    {
        removed_count += core::remove_regular_files_in_tree(
            rootfs, library_directory, ".la", [](std::string_view path)
            { return path.find("ImageMagick") != std::string_view::npos; });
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

/// @brief Makes the installers of a rebuild write every file, as a first install does.
///
/// @details Without these variables CMake skips "Up-to-date" files,
/// ExtUtils::Install identical ones, and pip a module that is installed
/// already ("Requirement already satisfied"), even an older version. Such a
/// file is missing from the rebuild's manifest. pip gets `--no-deps` with
/// `--force-reinstall`, as the books advise for reinstalling a module: they
/// install each module from its own wheel with `--no-index`, so a forced
/// reinstall of its dependencies would not find them. Values the package
/// sets itself win.
///
/// @param env Package environment; receives the variables.
/// @throws std::bad_alloc If a variable cannot be stored.
void set_reinstall_environment(std::map<std::string, std::string> &env)
{
    for (const char *name :
         {"CMAKE_INSTALL_ALWAYS", "EU_INSTALL_ALWAYS_COPY", "PIP_FORCE_REINSTALL", "PIP_NO_DEPS"})
        env.try_emplace(name, "1");
}

/// @brief Tells whether a rebuild installs another version than the installed one.
///
/// @details Both versions come from infer_node_version(), as the database
/// records them. A version that is not known counts as unchanged, which
/// keeps files.
///
/// @param database Installed-package database as read when the run started.
/// @param node Package being rebuilt.
/// @return True only when the database records the package with a known
///     version and the node has another known one.
/// @throws std::bad_alloc If memory runs out.
bool installs_other_version(const InstalledDatabase &database, const core::PackageNode &node)
{
    const auto record = database.packages.find(node.node_id);
    if (record == database.packages.end() || record->second.version.empty())
        return false;
    const std::string version = infer_node_version(node);
    return !version.empty() && version != record->second.version;
}

/// @brief Tells whether a rebuild keeps a file of its previous install that it did not write.
///
/// @details Installers leave files alone that are in place already: CMake
/// and ExtUtils::Install skip unchanged ones, pip a whole installed module,
/// and many packages install a configuration file only when it is missing
/// (OpenSSH's `sshd_config`, sudo's `sudoers`) or create state only once
/// (`dbus-uuidgen --ensure`). Removing such a file would break the package.
/// A rebuild of the same version therefore keeps every file it did not
/// write; a new version drops them, except below `/etc` and `/var` (dpkg
/// keeps obsolete configuration files the same way).
///
/// @param path In-root path of the previous manifest's entry.
/// @param version_changed Whether the rebuild installs another version.
/// @return True when the entry stays, on disk and in the new manifest.
/// @throws None.
bool keeps_unwritten_entry(const std::string &path, bool version_changed)
{
    return !version_changed || core::is_same_or_below(path, "/etc") ||
           core::is_same_or_below(path, "/var");
}

/// @brief Tells whether a manifest path still exists in the target.
///
/// @details The parent is resolved inside the target, as the chroot would
/// resolve it, and the entry itself is not followed, so a link a package
/// planted never leads the lookup onto the host.
///
/// @param rootfs Target root filesystem.
/// @param path In-root path of a manifest entry.
/// @return True when an entry of any type exists at @p path.
/// @throws std::runtime_error If a directory on the way cannot be looked up,
///     as uninstall_package_manifest() would fail on it (one that is no
///     longer a directory included).
bool present_in_target(const std::filesystem::path &rootfs, const std::string &path)
{
    const std::filesystem::path relative = core::normal_path(path).relative_path();
    if (relative.empty() || *relative.begin() == "..")
        return false;
    const core::FileDescriptor parent =
        core::open_directory_in_root(rootfs, relative.parent_path(), false);
    struct stat info{};
    return parent &&
           ::fstatat(parent.get(), relative.filename().c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
}

/// @brief What replacing a rebuilt package's previous install did.
struct ReplacedInstall
{
    /// @brief Number of entries of the previous install removed from the target.
    std::size_t removed = 0;
    /// @brief In-root paths of the previous install kept although the rebuild did not write them.
    std::vector<std::string> kept;
};

/// @brief Replaces a rebuilt package's previous install by its new one.
///
/// @details Runs after the new version is installed and its manifest is
/// computed, so a failed rebuild leaves the old version in place and a
/// rebuild of a tool the build itself needs (bash, make, gcc on a live
/// system) keeps working. Entries the new install wrote again keep the old
/// manifest's `preexisting` flag: the old files were the package's own, not
/// another package's. An entry the new install did not write either stays
/// (keeps_unwritten_entry(); it is added to @p fresh while it still exists)
/// or is removed. Paths of the new install and of other packages are never
/// removed.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory holding legacy manifests.
/// @param replaced Manifest of the previous install.
/// @param fresh Manifest of the new install; its `preexisting` flags are
///     corrected and the kept entries added.
/// @param version_changed Whether the rebuild installs another version.
/// @return The number of removed entries and the kept paths.
/// @throws std::runtime_error If a manifest cannot be read or a file cannot
///     be looked up or removed.
ReplacedInstall replace_previous_install(const std::filesystem::path &rootfs,
                                         const std::filesystem::path &log_dir,
                                         const PackageManifest &replaced, PackageManifest &fresh,
                                         bool version_changed)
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

    ReplacedInstall result;
    PackageManifest obsolete;
    obsolete.node_id = replaced.node_id;
    obsolete.node_hash = replaced.node_hash;
    for (const TrackedFile &tracked : replaced.files)
    {
        if (protected_paths.contains(tracked.path))
            continue;
        if (!keeps_unwritten_entry(tracked.path, version_changed))
        {
            obsolete.files.push_back(tracked);
        }
        else if (present_in_target(rootfs, tracked.path))
        {
            fresh.files.push_back(tracked);
            result.kept.push_back(tracked.path);
        }
    }
    if (!result.kept.empty())
        std::ranges::sort(fresh.files, {}, &TrackedFile::path);
    if (!obsolete.files.empty())
        result.removed = uninstall_package_manifest(obsolete, rootfs, protected_paths);
    return result;
}

/// @brief Reports the files a rebuild kept from its previous install.
///
/// @param node_id Rebuilt package.
/// @param kept In-root paths of the kept entries; nothing is reported when empty.
/// @param package_log_path Package log that receives the list.
/// @throws None (a log that cannot be opened only loses the list).
void report_kept_files(const std::string &node_id, const std::vector<std::string> &kept,
                       const std::filesystem::path &package_log_path)
{
    if (kept.empty())
        return;
    std::cout << "[KEEP]  " << node_id << ": kept " << kept.size()
              << (kept.size() == 1 ? " file" : " files")
              << " of the previous install that the rebuild did not write again"
              << " (listed in its log)\n";
    std::ofstream log(package_log_path, std::ios::app);
    log << "alfs-next: kept from the previous install (not written again by this one):\n";
    for (const std::string &path : kept)
        log << "  " << path << '\n';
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

/// @details See the declaration: the reason goes to the package log and the
/// terminal, and the checkpoint marks the node failed.
void Executor::PlanRun::fail_source_tree(NodeRun &run, std::string_view what, std::string reason)
{
    run.source_tree_error = std::move(reason);
    std::ofstream(run.package_log_path, std::ios::app)
        << "[SOURCES] " << what << ' ' << run.node.node_id << ":\n"
        << run.source_tree_error << '\n';
    std::cerr << "[ERROR] " << what << ' ' << run.node.node_id << ": " << run.source_tree_error
              << '\n';
    run.state["status"] = "failed";
    record_package_metrics(run);
    persist_node_state(run);
}

/// @brief Builds and installs one node, tracking its files and recording the result.
/// @param run Evaluated node state.
/// @return False when a package command fails, or the node's source tree cannot be prepared
///         or (a link in place of the sources directory) cleaned up.
/// @throws std::runtime_error If a filesystem, tracking, or export operation fails.
bool Executor::PlanRun::install_node(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    start_package(run);
    const std::filesystem::path previous_manifest_path =
        find_package_manifest(opts_.rootfs_dir, opts_.log_dir, node.node_id);
    // A full rebuild replaces the previous install: its files stay in place
    // until the new version is installed (see replace_previous_install).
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
        fail_source_tree(run, "Failed preparing the source tree of", error.what());
        return false;
    }
    // Installers that skip files already in place would leave them out of
    // the rebuild's manifest.
    if (replaced_manifest)
        set_reinstall_environment(run.env);
    // The sandbox mounts are reset only after the build and its cleanup.
    return build_and_record(run, previous_manifest_path, replaced_manifest);
}

/// @brief Starts a node's installation: its measurements, package log, and event.
///
/// @details Measures the rootfs and records the start time, creates (or
/// truncates) the package log, writes the `package_started` event, and
/// chooses the working directory of the package's commands.
///
/// @param run Node state; receives the rootfs size, start time, log path, and working
///        directory.
/// @throws std::runtime_error If the package log cannot be created.
void Executor::PlanRun::start_package(NodeRun &run) const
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
}

/// @brief Runs a node's commands, then cleans up and records the finished install.
///
/// @details A multi-unit package's environment state file is removed when
/// this returns after a successful build and kept for `--resume` after a
/// failure.
///
/// @param run Node state with the prepared source tree.
/// @param previous_manifest_path Manifest of the previous install, or empty.
/// @param replaced_manifest The previous install that a full rebuild replaces, if any.
/// @return False when a package command fails or a link replaced the sources directory.
/// @throws std::runtime_error If a filesystem, tracking, or export operation fails.
bool Executor::PlanRun::build_and_record(NodeRun &run,
                                         const std::filesystem::path &previous_manifest_path,
                                         const std::optional<PackageManifest> &replaced_manifest)
{
    const core::PackageNode &node = run.node;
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
    // A command of this package may have replaced the sources directory with a link, which
    // removing the tree or the environment file would follow onto the host.
    if (std::string problem = detail::sources_directory_problem(opts_); !problem.empty())
    {
        if (env_state_cleanup_guard)
            env_state_cleanup_guard->keep();
        fail_source_tree(run, "Refusing to clean up after", std::move(problem));
        return false;
    }

    std::optional<PackageManifest> manifest = finish_tree_and_tracking(run);
    if (manifest)
    {
        commit_manifest(run, *manifest, previous_manifest_path, replaced_manifest);
    }
    else if (replaced_manifest)
    {
        std::cout << "[NOTE]  " << node.node_id
                  << ": file tracking is off, so files of the previous install were kept\n";
    }
    complete_node(run);
    return true;
}

/// @brief Removes or keeps the node's tree around the end of its file tracking.
///
/// @details The tree's size is recorded for the next placement decision. A
/// tree that is not kept is removed before the tracking ends; a kept tree is
/// moved to /usr/src after it, so it is not part of the package's files.
///
/// @param run Node state after its commands succeeded.
/// @return The package's manifest, or nothing when files are not tracked.
/// @throws std::runtime_error If the tree cannot be removed or moved, or the tracking fails.
std::optional<PackageManifest> Executor::PlanRun::finish_tree_and_tracking(NodeRun &run)
{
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
    return manifest;
}

/// @brief Makes a tracked install final: replaces the previous one and stores the manifest.
///
/// @details On a full rebuild the previous install's files that the new one
/// lacks are removed or kept (replace_previous_install()), and both are
/// reported. The overlay journal is discarded once the manifest is saved.
///
/// @param run Node state.
/// @param manifest The new install's manifest; a rebuild corrects its `preexisting` flags and
///        adds the kept entries.
/// @param previous_manifest_path Manifest of the previous install, or empty.
/// @param replaced_manifest The previous install that a full rebuild replaces, if any.
/// @throws std::runtime_error If a manifest cannot be read or written, or a file cannot be
///         looked up or removed.
void Executor::PlanRun::commit_manifest(
    NodeRun &run, PackageManifest &manifest, const std::filesystem::path &previous_manifest_path,
    const std::optional<PackageManifest> &replaced_manifest) const
{
    const core::PackageNode &node = run.node;
    ReplacedInstall replaced;
    if (replaced_manifest)
    {
        replaced =
            replace_previous_install(opts_.rootfs_dir, opts_.log_dir, *replaced_manifest, manifest,
                                     installs_other_version(installed_database_, node));
    }
    store_manifest(run, manifest, previous_manifest_path);
    if (replaced.removed > 0)
    {
        std::cout << "[CLEAN] Removed " << replaced.removed << " files the previous install of "
                  << node.node_id << " had and this one does not\n";
    }
    report_kept_files(node.node_id, replaced.kept, run.package_log_path);
    // The manifest is saved; the journal is no longer needed.
    if (run.overlay_staging)
    {
        run.overlay_staging->discard();
    }
}

/// @brief Records a node as built: its measurements, `[OK]` line, checkpoint, and database entry.
/// @param run Node state after its install was recorded.
/// @throws std::runtime_error If the checkpoint or the installed-package database cannot be
///         written.
void Executor::PlanRun::complete_node(NodeRun &run)
{
    const core::PackageNode &node = run.node;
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
