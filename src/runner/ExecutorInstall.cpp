#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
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

/// @brief Prints the final lines of a package log after a failed command.
///
/// @param path Path to the package log file.
void print_package_log_tail(const std::filesystem::path &path)
{
    std::ifstream input(path);
    std::deque<std::string> tail;
    std::string line;
    while (std::getline(input, line))
    {
        if (tail.size() == 40)
            tail.pop_front();
        tail.push_back(line);
    }
    std::cerr << "[LOG] " << path.string() << '\n';
    if (!input && !input.eof())
    {
        std::cerr << "[LOG] Unable to read package log.\n";
        return;
    }
    for (const auto &entry : tail)
        std::cerr << "  " << entry << '\n';
}

/// @brief Removes temporary step-environment state files on scope exit.
class ScopedEnvStateFile
{
public:
    /// @brief Stores and clears any stale temporary step-environment state files.
    ///
    /// @param path Host-side path of the temporary environment state file.
    /// @throws None.
    explicit ScopedEnvStateFile(std::filesystem::path path)
        : path_(std::move(path))
    {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    /// @brief Removes temporary environment state files if they exist.
    ///
    /// @throws None.
    ~ScopedEnvStateFile()
    {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    ScopedEnvStateFile(const ScopedEnvStateFile &) = delete;
    ScopedEnvStateFile &operator=(const ScopedEnvStateFile &) = delete;
    ScopedEnvStateFile(ScopedEnvStateFile &&) = delete;
    ScopedEnvStateFile &operator=(ScopedEnvStateFile &&) = delete;

private:
    std::filesystem::path path_;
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

/// @brief Lists the directories directly below @p directory.
/// @param directory Directory to scan.
/// @return Paths of its subdirectories.
/// @throws std::filesystem::filesystem_error If the directory cannot be read.
std::vector<std::filesystem::path> subdirectories(const std::filesystem::path &directory)
{
    std::vector<std::filesystem::path> result;
    for (const auto &entry : std::filesystem::directory_iterator(directory))
    {
        if (entry.is_directory())
        {
            result.push_back(entry.path());
        }
    }
    return result;
}

/// @brief Extracts an archive without a single top directory into a directory of its own.
/// @param archive_path Archive in the sources directory.
/// @param tree Directory to create and extract into.
/// @return @p tree.
/// @throws std::runtime_error If the directory cannot be created or extraction fails.
std::filesystem::path extract_into_own_directory(const std::filesystem::path &archive_path,
                                                 const std::filesystem::path &tree)
{
    remove_tree_forcibly(tree);
    std::error_code error;
    if (!std::filesystem::create_directory(tree, error) && error)
        throw std::runtime_error("Unable to create source tree " + tree.string() + ": " +
                                 error.message());
    try
    {
        extract_archive(archive_path, tree);
    }
    catch (const std::exception &extract_error)
    {
        throw std::runtime_error("Unable to extract " + archive_path.filename().string() + ": " +
                                 extract_error.what());
    }
    return tree;
}

/// @brief Replaces any leftover source trees with a fresh extraction of an archive.
///
/// @details An archive without a single top directory (files at its top, like
/// `docbook-xml-4.5.zip`) is extracted into a directory named after the
/// archive (`detail::archive_stem`), as the book's "use unzip" note does.
///
/// @param sources_dir Host sources directory holding the archive.
/// @param archive Primary source archive of the package.
/// @param tree_parent Directory the tree is extracted into: @p sources_dir, or
///        the RAM or fast disk tree directory (PlanRun::build_tree_root).
/// @return The source tree: the archive's top directory or the created one.
/// @throws std::runtime_error If cleanup or extraction fails, or the archive
///         does not create exactly one top-level directory.
std::filesystem::path extract_fresh_source_tree(const std::filesystem::path &sources_dir,
                                                const core::SourceArtifact &archive,
                                                const std::filesystem::path &tree_parent)
{
    for (const std::filesystem::path &stale_directory : subdirectories(sources_dir))
    {
        try
        {
            // Trees may hold read-only directories (Go module caches, test fixtures).
            remove_tree_forcibly(stale_directory);
        }
        catch (const std::exception &remove_error)
        {
            throw std::runtime_error("Unable to remove stale source tree " +
                                     stale_directory.string() + ": " + remove_error.what());
        }
    }

    const std::filesystem::path archive_path = sources_dir / archive.filename;
    std::optional<std::string> top;
    try
    {
        top = single_top_directory(list_archive(archive_path));
    }
    catch (const std::exception &error)
    {
        throw std::runtime_error("Unable to read " + archive.filename + ": " + error.what());
    }
    if (!top)
        return extract_into_own_directory(archive_path,
                                          tree_parent / detail::archive_stem(archive.filename));

    std::set<std::string> existing_entries;
    for (const auto &entry : std::filesystem::directory_iterator(tree_parent))
    {
        existing_entries.insert(entry.path().filename().string());
    }
    try
    {
        extract_archive(archive_path, tree_parent);
    }
    catch (const std::exception &error)
    {
        throw std::runtime_error("Unable to extract " + archive.filename + ": " + error.what());
    }

    std::vector<std::filesystem::path> new_directories;
    for (const auto &entry : std::filesystem::directory_iterator(tree_parent))
    {
        if (!existing_entries.contains(entry.path().filename().string()) && entry.is_directory())
        {
            new_directories.push_back(entry.path());
        }
    }
    if (new_directories.empty())
    {
        throw std::runtime_error("Unable to determine the extracted source directory for " +
                                 archive.filename + ".");
    }
    if (new_directories.size() > 1)
    {
        throw std::runtime_error("Archive " + archive.filename +
                                 " created multiple top-level directories; cannot select a "
                                 "source tree.");
    }
    return new_directories.front();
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

/// @brief Chooses the parallel job count of a package.
///
/// @param options Build options: the job count and whether to adapt it to memory.
/// @param previous_peak_kb Largest process of an earlier build of the package, or 0.
/// @param estimated_disk_mb Disk space the book gives for the package, or 0.
/// @param ram_tree_kb Memory the package's tree in RAM may still take, or 0.
/// @param note Receives why the count was chosen; empty when `adaptive_jobs` is off.
/// @return The configured count, or the count that fits in the memory usable now.
/// @throws None.
int package_job_count(const BuildOptions &options, std::int64_t previous_peak_kb,
                      double estimated_disk_mb, std::int64_t ram_tree_kb, std::string &note)
{
    note.clear();
    if (!options.adaptive_jobs)
        return options.jobs;
    const CpuResources cpu = probe_cpu();
    const std::int64_t available_kb = probe_memory().usable_kb();
    const std::int64_t per_job_kb = estimate_job_memory_kb(previous_peak_kb, estimated_disk_mb);
    const JobDecision decision =
        choose_package_jobs({.max_jobs = options.jobs,
                             .usable_cpus = cpu.usable,
                             .available_kb = available_kb,
                             .reserve_kb = (options.memory_reserve_mb * 1024) + ram_tree_kb,
                             .per_job_kb = per_job_kb});
    note = "-j" + std::to_string(decision.jobs) +
           (decision.memory_limited ? ", limited by memory" : "") + " (" +
           std::to_string(available_kb / 1024) + " MiB available, " +
           std::to_string(options.memory_reserve_mb) + " MiB reserved, " +
           (ram_tree_kb > 0 ? std::to_string(ram_tree_kb / 1024) + " MiB for the tree in RAM, "
                            : std::string{}) +
           "~" + std::to_string(per_job_kb / 1024) + " MiB per job" +
           (previous_peak_kb > 0 ? " measured" : " estimated") + ", " + std::to_string(cpu.usable) +
           " CPUs, at most " + std::to_string(options.jobs) + ")";
    return decision.jobs;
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
        std::ofstream package_log(run.package_log_path, std::ios::trunc);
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
                                        (".alfs-env-" + package_file_id(node.node_id) + ".sh"));
    }
    const bool succeeded = run.has_resume_units ? run_resume_units(run, persist_environment)
                                                : run_package_session(run);
    if (!succeeded)
    {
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
            std::cout << "[CLEAN] Removed " << replaced_removed
                      << " files the previous install of " << node.node_id
                      << " had and this one does not\n";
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
    if (run.state.contains("peak_rss_kb"))
    {
        std::cout << " (peak memory "
                  << format_memory_kb(run.state["peak_rss_kb"].get<std::int64_t>()) << ")";
    }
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
    return run.primary_archive &&
           std::any_of(opts_.keep_build_trees.begin(), opts_.keep_build_trees.end(),
                       [&](const std::string &entry)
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

/// @brief Sets the parallel job count of a package for make, ninja, CMake, and Cargo.
///
/// @details `MAKEFLAGS` always gets the count. `NINJAJOBS` (read by the ninja LFS
/// builds), `CMAKE_BUILD_PARALLEL_LEVEL`, and `CARGO_BUILD_JOBS` get it unless
/// the node sets them itself, so ninja and Cargo no longer start a job per
/// processor behind `jobs`. With `adaptive_jobs` the choice and its reason go to
/// the console and the package log.
///
/// @param run Node state; receives the variables in its environment.
/// @throws None.
void Executor::PlanRun::set_job_environment(NodeRun &run) const
{
    std::string note;
    const int jobs =
        package_job_count(opts_, run.previous_state.value("peak_rss_kb", std::int64_t{0}),
                          run.node.estimated_disk_mb, run.ram_tree_kb, note);
    const std::string count = std::to_string(jobs);
    run.env["MAKEFLAGS"] = "-j" + count;
    for (const char *name : {"NINJAJOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "CARGO_BUILD_JOBS"})
        run.env.try_emplace(name, count);
    if (note.empty())
        return;
    std::cout << "[JOBS] " << run.node_id << ": " << note << "\n" << std::flush;
    if (!run.package_log_path.empty())
    {
        std::ofstream log(run.package_log_path, std::ios::app);
        log << "alfs-next: parallel jobs " << note << '\n';
    }
}

/// @brief Extracts (or reuses) the source tree, sets the environment, and stages the kernel config.
/// @param run Node state; receives the source tree and environment.
/// @throws std::runtime_error If extraction or kernel config staging fails.
void Executor::PlanRun::prepare_source_tree(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    if (run.primary_archive)
    {
        run.extracted_source_dir = resumable_source_tree(run);
        if (!run.extracted_source_dir)
            run.extracted_source_dir = extract_fresh_source_tree(
                opts_.sources_dir, *run.primary_archive, build_tree_root(decide_build_tree(run)));
        mount_build_tree(run);
    }

    run.env = run.effective().env_overrides;
    set_job_environment(run);
    if (detail::is_chroot_context(node.context))
    {
        run.env["LFS"] = "/";
    }

    if (!run.kernel_node || !configured_kernel_)
    {
        return;
    }
    if (!run.extracted_source_dir)
    {
        throw std::runtime_error("Kernel configuration requires an extracted kernel source tree.");
    }
    std::error_code copy_error;
    std::filesystem::copy_file(*configured_kernel_,
                               *run.extracted_source_dir / ".alfs-kernel-config",
                               std::filesystem::copy_options::overwrite_existing, copy_error);
    if (copy_error)
    {
        throw std::runtime_error("Unable to stage the configured kernel .config: " +
                                 copy_error.message());
    }
}

/// @brief Joins a step's commands into one script.
///
/// @details Kernel nodes get their configuration command (`make defconfig`,
/// or the staged `.config` plus `make olddefconfig`) once: after
/// `make mrproper`, or before the first other `make`. Chroot scripts source
/// `/etc/profile.d` first.
///
/// @param run Node state; tracks whether the kernel was configured.
/// @param step Build step.
/// @return Script to run, or an empty string when the step has no commands.
/// @throws std::runtime_error If the kernel tree is missing or a download cannot be staged.
std::string Executor::PlanRun::compose_step_script(NodeRun &run, const core::BuildStep &step) const
{
    const core::PackageNode &node = run.node;
    const auto append_kernel_configuration = [&](std::string &script)
    {
        if (!run.kernel_node || run.kernel_configuration_applied)
        {
            return;
        }
        if (!run.extracted_source_dir)
        {
            throw std::runtime_error(
                "Kernel configuration requires an extracted kernel source tree.");
        }
        run.kernel_configuration_applied = true;
        detail::append_script(script, configured_kernel_
                                          ? "cp .alfs-kernel-config .config && make olddefconfig"
                                          : "make defconfig");
    };

    std::string script;
    for (const std::string &original_command : step.commands)
    {
        const std::string command = detail::effective_command(step, node, original_command);
        const bool make_command = run.kernel_node && detail::is_make_command(command);
        const bool mrproper_command = make_command && command.find("mrproper") != std::string::npos;
        if (make_command && !mrproper_command)
        {
            append_kernel_configuration(script);
        }
        detail::append_script(script, command);
        if (mrproper_command)
        {
            append_kernel_configuration(script);
        }
    }
    if (!script.empty() && detail::is_chroot_context(node.context))
    {
        script = std::string(detail::kChrootProfileSource) + "\n" + script;
    }
    return script;
}

/// @brief Runs a node without resume units as one shell session.
///
/// @details One session runs every step in order, so exports and the
/// working directory carry over between steps.
///
/// @param run Prepared node state.
/// @return False when the session fails.
/// @throws std::runtime_error If the sandbox cannot be started.
bool Executor::PlanRun::run_package_session(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    std::string package_script;
    for (const core::BuildStep &step : node.steps)
    {
        if (step.role == core::CommandRole::Test && !run.run_tests)
        {
            continue;
        }
        std::string step_script = compose_step_script(run, step);
        if (step_script.empty())
        {
            continue;
        }
        if (step.allow_failure)
        {
            step_script = detail::allow_failure_session_script(step_script);
        }
        detail::append_script(package_script, step_script);
    }
    if (package_script.empty())
    {
        return true;
    }
    if (run.extracted_source_dir)
    {
        package_script = detail::command_in_source_tree(package_script, *run.extracted_source_dir,
                                                        opts_.sources_dir, node.context);
    }
    if (progress_display_)
    {
        progress_display_->set_step(std::to_string(node.steps.size()) +
                                    (node.steps.size() == 1 ? " step" : " steps") +
                                    " in one session");
    }
    const int rc = jail_.run_in_context(node.context, package_script, run.env, run.workdir,
                                        run.env_preamble, run.package_log_path, opts_.verbose);
    run.peak_rss_kb = std::max(run.peak_rss_kb, jail_.last_peak_rss_kb());
    if (rc == 0)
    {
        return true;
    }
    std::cerr << "[ERROR] Package " << node.node_id << " failed with exit code " << rc << "\n";
    print_package_log_tail(run.package_log_path);
    run.state["status"] = "failed";
    record_package_metrics(run);
    persist_node_state(run);
    return false;
}

/// @brief Runs a node step by step, checkpointing each resume unit.
///
/// @param run Prepared node state.
/// @param persist_environment Whether exports carry over between steps
///        through the saved environment file.
/// @return False when a step that may not fail fails.
/// @throws std::runtime_error If the sandbox or checkpoint fails.
bool Executor::PlanRun::run_resume_units(NodeRun &run, bool persist_environment)
{
    const core::PackageNode &node = run.node;
    const std::filesystem::path env_state_host_path =
        opts_.sources_dir / (".alfs-env-" + package_file_id(node.node_id) + ".sh");
    const std::string env_state_sandbox_path =
        node.context == core::ExecContext::HostCrossUser
            ? env_state_host_path.string()
            : ("/sources/" + env_state_host_path.filename().string());
    const std::string env_state_source =
        "_alfs_env_state=" + detail::shell_quote(env_state_sandbox_path) + "\n" +
        "if [ -r \"$_alfs_env_state\" ]; then . \"$_alfs_env_state\"; fi\n";

    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const core::BuildStep &step = node.steps[step_index];
        if (!step.resume_unit.empty() && step_index < run.first_invalid_step)
        {
            std::cout << "[SKIP]  " << node.node_id << "/" << step.resume_unit
                      << " already completed\n";
            continue;
        }
        if (step.role == core::CommandRole::Test && !run.run_tests)
        {
            // Record a skipped test unit as done; otherwise every --resume
            // would restart the group from this unit. A later run with tests
            // enabled re-runs it anyway.
            if (!step.resume_unit.empty())
            {
                run.state["units"][step.resume_unit] = {
                    {"status", "completed"},
                    {"node_hash", run.effective().compute_step_hash(step, run.inherited_env)}};
                persist_node_state(run);
            }
            continue;
        }

        report_step(step_index, node.steps.size(), step);
        std::string step_script = compose_step_script(run, step);
        if (!step_script.empty())
        {
            if (persist_environment)
            {
                step_script = detail::persist_step_environment(step_script, env_state_source);
            }
            if (step.allow_failure)
            {
                step_script = detail::allow_failure_script(step_script);
            }
            if (run.extracted_source_dir)
            {
                step_script = detail::command_in_source_tree(step_script, *run.extracted_source_dir,
                                                             opts_.sources_dir, node.context);
            }
            const int rc =
                jail_.run_in_context(node.context, step_script, run.env, run.workdir,
                                     run.env_preamble, run.package_log_path, opts_.verbose);
            run.peak_rss_kb = std::max(run.peak_rss_kb, jail_.last_peak_rss_kb());
            // A step ended by a stop request failed even when its failure is tolerated.
            if (rc != 0 && (!step.allow_failure || build_stop_requested()))
            {
                std::cerr << "[ERROR] Package " << node.node_id
                          << (step.resume_unit.empty() ? "" : " unit " + step.resume_unit)
                          << (build_stop_requested() ? " was interrupted (exit code "
                                                     : " failed with exit code ")
                          << rc << (build_stop_requested() ? ")\n" : "\n");
                print_package_log_tail(run.package_log_path);
                run.state["status"] = "failed";
                record_package_metrics(run);
                if (!step.resume_unit.empty())
                {
                    persist_unit(run, step, "failed");
                }
                else
                {
                    persist_node_state(run);
                }
                return false;
            }
        }
        if (!step.resume_unit.empty())
        {
            persist_unit(run, step, "completed");
            std::cout << "[OK]    " << node.node_id << "/" << step.resume_unit << " completed\n";
        }
        if (build_stop_requested() && step_index + 1 < node.steps.size())
        {
            // Stop between steps; --resume continues with the next unit.
            std::cerr << "[STOP]  " << node.node_id << " interrupted before its next step\n";
            run.state["status"] = "failed";
            record_package_metrics(run);
            persist_node_state(run);
            return false;
        }
    }
    return true;
}

void Executor::PlanRun::report_step(std::size_t step_index, std::size_t step_count,
                                    const core::BuildStep &step)
{
    if (!progress_display_)
    {
        return;
    }
    std::string text = nlohmann::json(step.role).get<std::string>() + " " +
                       std::to_string(step_index + 1) + "/" + std::to_string(step_count);
    if (!step.resume_unit.empty())
    {
        text += " " + step.resume_unit;
    }
    progress_display_->set_step(std::move(text));
}

/// @brief Records a resume unit's status (and a group member's) and saves the checkpoint.
/// @param run Node state.
/// @param step Step with a resume unit.
/// @param status `completed` or `failed`.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::persist_unit(NodeRun &run, const core::BuildStep &step,
                                     const std::string &status)
{
    const nlohmann::json unit = {
        {"status", status},
        {"node_hash", run.effective().compute_step_hash(step, run.inherited_env)}};
    run.state["units"][step.resume_unit] = unit;
    if (step.resume_unit.starts_with("package:"))
    {
        run.state["subpackages"][step.resume_unit] = unit;
    }
    persist_node_state(run);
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
    save_package_manifest(manifest, manifest_path);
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
    const std::int64_t previous = run.state.value("peak_rss_kb", std::int64_t{0});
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
    const double disk_delta_mb = (static_cast<long double>(rootfs_bytes_after) -
                                  static_cast<long double>(run.rootfs_bytes_before)) /
                                 (1024.0L * 1024.0L);
    run.state["elapsed_seconds"] = static_cast<std::int64_t>(elapsed_seconds);
    run.state["disk_delta_mb"] = disk_delta_mb;
    record_peak_memory(run);
    return static_cast<std::int64_t>(elapsed_seconds);
}

} // namespace alfs::runner
