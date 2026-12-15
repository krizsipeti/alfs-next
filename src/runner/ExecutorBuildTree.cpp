#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HostResources.hpp"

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
/// @brief Directory of the trees built in RAM.
/// @param options Build options.
/// @return `<ram_tree_dir>/alfs-next-<uid>`.
/// @throws None.
std::filesystem::path ram_tree_root(const BuildOptions &options)
{
    return options.ram_tree_dir / ("alfs-next-" + std::to_string(::getuid()));
}

/// @brief Directory of the trees built on the fast disk.
/// @param options Build options.
/// @return `<build_tree_dir>/alfs-next-trees`, or empty without a fast disk.
/// @throws None.
std::filesystem::path disk_tree_root(const BuildOptions &options)
{
    return options.build_tree_dir.empty() ? std::filesystem::path{}
                                          : options.build_tree_dir / "alfs-next-trees";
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

/// @brief Removes the trees an earlier package left in a tree directory.
/// @param root RAM or fast disk tree directory; nothing happens when it is missing.
/// @throws std::runtime_error If a tree cannot be removed.
void remove_stale_trees(const std::filesystem::path &root)
{
    std::error_code error;
    if (root.empty() || !std::filesystem::is_directory(root, error))
        return;
    for (const auto &entry : std::filesystem::directory_iterator(root))
    {
        std::filesystem::remove_all(entry.path(), error);
        if (error)
            throw std::runtime_error("Unable to remove stale build tree " + entry.path().string() +
                                     ": " + error.message());
    }
}

/// @brief Tells whether a tree was extracted outside the sources directory.
/// @param tree Extracted tree.
/// @param sources_dir Sources directory.
/// @return True for a tree in RAM or on the fast disk.
/// @throws None.
bool outside_sources(const std::filesystem::path &tree, const std::filesystem::path &sources_dir)
{
    return tree.parent_path().lexically_normal() != sources_dir.lexically_normal();
}
} // namespace

std::optional<std::filesystem::path>
Executor::PlanRun::resumable_source_tree(const NodeRun &run) const
{
    if (!run.has_resume_units || run.first_invalid_step == 0)
        return std::nullopt;
    std::filesystem::path recorded = run.previous_state.value("build_tree_path", "");
    if (!recorded.empty() && non_empty_directory(recorded))
        return recorded;
    std::filesystem::path previous_tree =
        opts_.sources_dir / detail::archive_stem(run.primary_archive->filename);
    if (non_empty_directory(previous_tree))
        return previous_tree;
    return std::nullopt;
}

BuildTreeLocation Executor::PlanRun::decide_build_tree(NodeRun &run) const
{
    run.ram_tree_kb = 0;
    if (opts_.build_tree_placement == BuildTreePlacement::Sources)
        return BuildTreeLocation::Sources;
    const std::int64_t previous_peak_kb = run.previous_state.value("peak_rss_kb", std::int64_t{0});
    PlacementInputs inputs{
        .placement = opts_.build_tree_placement,
        .tree_kb = estimate_build_tree_kb(
            run.previous_state.value("build_tree_kb", std::int64_t{0}), run.node.estimated_disk_mb),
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
    // A failed package keeps its tree for resuming; the next fresh one removes it.
    remove_stale_trees(ram_tree_root(opts_));
    remove_stale_trees(disk_tree_root(opts_));
    if (location == BuildTreeLocation::Sources)
        return opts_.sources_dir;
    const std::filesystem::path root =
        location == BuildTreeLocation::Ram ? ram_tree_root(opts_) : disk_tree_root(opts_);
    std::error_code error;
    std::filesystem::create_directories(root, error);
    if (error)
        throw std::runtime_error("Unable to create build tree directory " + root.string() + ": " +
                                 error.message());
    std::filesystem::permissions(root, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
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
    std::error_code error;
    std::filesystem::remove_all(tree, error);
    if (error)
        throw std::runtime_error("Package succeeded, but source cleanup failed for " +
                                 tree.string() + ": " + error.message());
    if (outside_sources(tree, opts_.sources_dir))
        std::filesystem::remove(opts_.sources_dir / tree.filename(), error);
}
} // namespace alfs::runner
