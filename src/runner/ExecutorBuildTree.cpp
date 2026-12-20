#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HostResources.hpp"
#include "alfs/runner/OverlayTracking.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Directory of the trees built in RAM for this build's rootfs.
/// @param options Build options.
/// @return `<ram_tree_dir>/alfs-next-<uid>/rootfs-<key>`.
/// @throws None.
std::filesystem::path ram_tree_root(const BuildOptions &options)
{
    return ram_build_tree_directory(options.ram_tree_dir, options.rootfs_dir);
}

/// @brief Directory of the trees built on the fast disk for this build's rootfs.
/// @param options Build options.
/// @return `<build_tree_dir>/alfs-next-trees/rootfs-<key>`, or empty without a fast disk.
/// @throws None.
std::filesystem::path disk_tree_root(const BuildOptions &options)
{
    return options.build_tree_dir.empty()
               ? std::filesystem::path{}
               : disk_build_tree_directory(options.build_tree_dir, options.rootfs_dir);
}

/// @brief Checks a tree directory and its shared parent before anything in them is used.
/// @param root Tree directory of this rootfs; nothing happens for an empty path.
/// @param create Creates both directories when they are missing.
/// @return Whether @p root exists afterwards.
/// @throws std::runtime_error If either directory is not private to the caller.
bool secure_tree_root(const std::filesystem::path &root, bool create)
{
    if (root.empty())
        return false;
    std::error_code error;
    const auto parent = root.parent_path();
    if (!create && !std::filesystem::exists(std::filesystem::symlink_status(parent, error)))
        return false;
    ensure_private_directory(parent);
    if (!create && !std::filesystem::exists(std::filesystem::symlink_status(root, error)))
        return false;
    ensure_private_directory(root);
    return true;
}

/// @brief Free space of the filesystem holding a directory.
/// @param directory Existing directory.
/// @return Free KiB for unprivileged users, or nothing when the directory is missing.
/// @throws None.
std::optional<std::int64_t> free_kb(const std::filesystem::path &directory)
{
    std::error_code error;
    if (directory.empty() || !std::filesystem::is_directory(directory, error))
        return std::nullopt;
    const std::filesystem::space_info space = std::filesystem::space(directory, error);
    if (error)
        return std::nullopt;
    return static_cast<std::int64_t>(space.available / 1024);
}

/// @brief Tells whether a path is a directory with at least one entry.
/// @param directory Path to check.
/// @return True for a non-empty directory (an empty one is only a mount point).
/// @throws None.
bool non_empty_directory(const std::filesystem::path &directory)
{
    std::error_code error;
    return std::filesystem::is_directory(directory, error) &&
           !std::filesystem::is_empty(directory, error) && !error;
}

/// @brief Removes the trees an earlier package of this rootfs left in a tree directory.
///
/// @details Trees may hold read-only directories (Go module caches, test
/// fixtures), so they are removed forcibly, and the empty mount point the
/// tree had in the sources directory goes with them.
///
/// @param root RAM or fast disk tree directory of this rootfs.
/// @param sources_dir Sources directory holding the mount points.
/// @throws std::runtime_error If the directory is not private or a tree cannot be removed.
void remove_stale_trees(const std::filesystem::path &root, const std::filesystem::path &sources_dir)
{
    if (!secure_tree_root(root, false))
        return;
    std::error_code error;
    const std::filesystem::directory_iterator entries(root, error);
    if (error)
        throw std::runtime_error("Unable to read build tree directory " + root.string() + ": " +
                                 error.message());
    for (const auto &entry : entries)
    {
        remove_tree_forcibly(entry.path());
        const auto mount_point = sources_dir / entry.path().filename();
        if (std::filesystem::is_directory(std::filesystem::symlink_status(mount_point, error)) &&
            std::filesystem::is_empty(mount_point, error))
            std::filesystem::remove(mount_point, error);
    }
}

/// @brief Tells whether a tree was extracted outside the sources directory.
/// @param tree Extracted tree.
/// @param sources_dir Sources directory.
/// @return True for a tree in RAM or on the fast disk.
/// @throws None.
bool outside_sources(const std::filesystem::path &tree, const std::filesystem::path &sources_dir)
{
    return core::normal_path(core::normal_path(tree).parent_path()) !=
           core::normal_path(sources_dir);
}
} // namespace

std::optional<std::filesystem::path>
Executor::PlanRun::resumable_source_tree(const NodeRun &run) const
{
    if (!run.has_resume_units || run.first_invalid_step == 0)
        return std::nullopt;
    const auto recorded_field = run.previous_state.find("build_tree_path");
    if (recorded_field != run.previous_state.end() && recorded_field->is_string())
    {
        // The checkpoint is a plain file: reuse (and later delete) a recorded
        // tree only as a direct child of this rootfs's own tree roots.
        std::filesystem::path recorded = core::normal_path(recorded_field->get<std::string>());
        const std::filesystem::path parent = recorded.parent_path();
        const bool owned_root =
            parent == core::normal_path(opts_.sources_dir) ||
            (parent == core::normal_path(ram_tree_root(opts_)) &&
             secure_tree_root(parent, false)) ||
            (parent == core::normal_path(disk_tree_root(opts_)) && secure_tree_root(parent, false));
        if (recorded.is_absolute() && recorded.filename() != ".." && owned_root &&
            non_empty_directory(recorded))
            return recorded;
        if (!recorded.empty() && !owned_root)
            std::cerr << "[WARN] Ignoring the recorded build tree " << recorded.string() << " of "
                      << run.node.node_id << ": it is not in a build-tree directory\n";
    }
    std::filesystem::path previous_tree =
        opts_.sources_dir / archive_stem(run.primary_archive->filename);
    if (non_empty_directory(previous_tree))
        return previous_tree;
    return std::nullopt;
}

BuildTreeLocation Executor::PlanRun::decide_build_tree(NodeRun &run) const
{
    run.ram_tree_kb = 0;
    if (opts_.build_tree_placement == BuildTreePlacement::Sources)
        return BuildTreeLocation::Sources;
    std::error_code missing_error;
    if (!opts_.build_tree_dir.empty() &&
        !std::filesystem::is_directory(opts_.build_tree_dir, missing_error))
    {
        // A missing fast disk directory is usually an unmounted disk: say so
        // instead of quietly treating it as "no fast disk configured".
        if (opts_.build_tree_placement == BuildTreePlacement::Disk)
            throw std::runtime_error("The fast disk directory " + opts_.build_tree_dir.string() +
                                     " does not exist (is the disk mounted?)");
        if (!fast_disk_missing_reported_)
        {
            fast_disk_missing_reported_ = true;
            std::cout << "[TREE] Fast disk directory " << opts_.build_tree_dir.string()
                      << " does not exist; trees use RAM or the sources directory.\n";
        }
    }
    const std::int64_t previous_peak_kb = core::json_int64(run.previous_state, "peak_rss_kb");
    PlacementInputs inputs{
        .placement = opts_.build_tree_placement,
        .tree_kb = estimate_build_tree_kb(core::json_int64(run.previous_state, "build_tree_kb"),
                                          run.node.estimated_disk_mb),
        .reserve_kb = opts_.memory_reserve_mb * 1024,
        .ram_free_kb = free_kb(opts_.ram_tree_dir),
        .disk_free_kb = free_kb(opts_.build_tree_dir),
        .sources_speed = std::nullopt,
        .disk_speed = std::nullopt,
        .pinned_to_sources = keeps_build_tree(run)};
    inputs.available_kb = probe_memory().usable_kb();
    const int jobs = std::max(1, std::min(opts_.jobs, static_cast<int>(probe_cpu().usable)));
    inputs.job_memory_kb =
        estimate_job_memory_kb(previous_peak_kb, run.node.estimated_disk_mb) * jobs;
    if (opts_.build_tree_placement == BuildTreePlacement::Auto && inputs.disk_free_kb)
    {
        if (!tree_storage_measured_)
        {
            tree_storage_measured_ = true;
            sources_speed_ = measure_storage_speed(opts_.sources_dir);
            disk_speed_ = measure_storage_speed(opts_.build_tree_dir);
            std::cout << "[TREE] Storage benchmark: sources "
                      << (sources_speed_ ? format_storage_speed(*sources_speed_) : "not writable")
                      << "; fast disk "
                      << (disk_speed_ ? format_storage_speed(*disk_speed_) : "not writable")
                      << '\n';
        }
        inputs.sources_speed = sources_speed_;
        inputs.disk_speed = disk_speed_;
    }
    const PlacementDecision decision = choose_build_tree_location(inputs);
    if (decision.location == BuildTreeLocation::Ram)
        run.ram_tree_kb = inputs.tree_kb + (inputs.tree_kb / 4);
    std::cout << "[TREE] " << run.node_id << ": " << build_tree_location_name(decision.location)
              << " (" << decision.reason << ")\n"
              << std::flush;
    if (!run.package_log_path.empty())
    {
        std::ofstream log(run.package_log_path, std::ios::app);
        log << "alfs-next: build tree in " << build_tree_location_name(decision.location) << " ("
            << decision.reason << ")\n";
    }
    return decision.location;
}

std::filesystem::path Executor::PlanRun::build_tree_root(BuildTreeLocation location) const
{
    if (opts_.build_tree_placement == BuildTreePlacement::Sources)
        return opts_.sources_dir;
    // A failed package keeps its tree for resuming; the next fresh one of the
    // same rootfs removes it. Other rootfs paths have trees of their own.
    remove_stale_trees(ram_tree_root(opts_), opts_.sources_dir);
    remove_stale_trees(disk_tree_root(opts_), opts_.sources_dir);
    if (location == BuildTreeLocation::Sources)
        return opts_.sources_dir;
    const std::filesystem::path root =
        location == BuildTreeLocation::Ram ? ram_tree_root(opts_) : disk_tree_root(opts_);
    (void)secure_tree_root(root, true);
    return root;
}

void Executor::PlanRun::mount_build_tree(NodeRun &run) const
{
    if (!run.extracted_source_dir)
        return;
    const std::filesystem::path &tree = *run.extracted_source_dir;
    run.state["build_tree_path"] = tree.string();
    if (outside_sources(tree, opts_.sources_dir))
        jail_.set_build_tree_mount(tree);
}

void Executor::PlanRun::record_build_tree_size(NodeRun &run)
{
    if (!run.extracted_source_dir)
        return;
    run.state["build_tree_kb"] = directory_size_kb(*run.extracted_source_dir);
}

void Executor::PlanRun::remove_source_tree(const NodeRun &run) const
{
    if (!run.extracted_source_dir)
        return;
    const std::filesystem::path &tree = *run.extracted_source_dir;
    try
    {
        remove_tree_forcibly(tree);
    }
    catch (const std::exception &error)
    {
        throw std::runtime_error("Package succeeded, but source cleanup failed for " +
                                 tree.string() + ": " + error.what());
    }
    std::error_code error;
    if (outside_sources(tree, opts_.sources_dir))
        std::filesystem::remove(opts_.sources_dir / tree.filename(), error);
}
} // namespace alfs::runner
