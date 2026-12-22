#include "alfs/runner/Executor.hpp"

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/BuildTreeKeeper.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Tells whether a directory is another one or lies below it, also through links.
/// @param path Directory to test.
/// @param base Directory that may contain it.
/// @return True when @p path is @p base or below it, as written or with links resolved.
/// @throws std::bad_alloc If memory runs out.
bool same_or_below_resolved(const std::filesystem::path &path, const std::filesystem::path &base)
{
    if (core::is_same_or_below(path, base))
        return true;
    std::error_code path_error;
    std::error_code base_error;
    const std::filesystem::path resolved_path = std::filesystem::weakly_canonical(path, path_error);
    const std::filesystem::path resolved_base = std::filesystem::weakly_canonical(base, base_error);
    return !path_error && !base_error && core::is_same_or_below(resolved_path, resolved_base);
}

/// @brief Refuses a directory the build keeps across packages inside the sources directory.
///
/// @details Before each package is extracted, every directory in the sources directory is
/// removed: stale trees, the members a group recipe unpacked, or the `../build-tests`
/// directory the SDL pages create beside their tree. A cache, log, package, or build tree
/// directory there would be wiped with them. A directory the options do not use (the build
/// tree directories while trees stay in sources, the package directory without export) is
/// not checked.
///
/// @param options Normalized build options.
/// @throws std::runtime_error If such a directory is the sources directory or lies below it,
///         as written or with symbolic links resolved.
void check_directories_outside_sources(const BuildOptions &options)
{
    const bool trees_elsewhere = options.build_tree_placement != BuildTreePlacement::Sources;
    const std::array<std::pair<std::string_view, const std::filesystem::path *>, 6> directories{{
        {"--cache-dir", &options.cache_dir},
        {"--source-cache-dir", &options.source_cache_dir},
        {"--build-tree-dir", trees_elsewhere ? &options.build_tree_dir : nullptr},
        {"The RAM tree directory", trees_elsewhere ? &options.ram_tree_dir : nullptr},
        {"The logs directory", &options.log_dir},
        {"--package-dir",
         options.package_format != PackageFormat::None ? &options.package_dir : nullptr},
    }};
    for (const auto &[name, directory] : directories)
    {
        if (directory == nullptr || directory->empty() ||
            !same_or_below_resolved(*directory, options.sources_dir))
            continue;
        throw std::runtime_error(std::string(name) + " (" + directory->string() +
                                 ") is inside the sources directory " +
                                 options.sources_dir.string() +
                                 ", whose subdirectories are removed before each package is "
                                 "extracted. Choose a directory outside it.");
    }
}

/// @brief Sets the process umask and restores the previous one on scope exit.
class ScopedUmask
{
public:
    /// @brief Installs @p mask as the process umask.
    /// @param mask Permission bits to clear from newly created files.
    explicit ScopedUmask(mode_t mask) noexcept
        : previous_(::umask(mask))
    {
    }
    ScopedUmask(const ScopedUmask &) = delete;
    ScopedUmask &operator=(const ScopedUmask &) = delete;
    ScopedUmask(ScopedUmask &&) = delete;
    ScopedUmask &operator=(ScopedUmask &&) = delete;

    /// @brief Restores the umask that was in effect before construction.
    ~ScopedUmask() { (void)::umask(previous_); }

private:
    mode_t previous_;
};

} // namespace

/// @brief Normalizes build paths and initializes the sandbox.
///
/// @param opts Build paths and execution options; relative paths become absolute.
/// @throws std::filesystem::filesystem_error If path normalization fails.
Executor::Executor(BuildOptions opts)
    : opts_(normalize_build_options(std::move(opts)))
    , jail_(opts_.rootfs_dir,
            opts_.target_mode == TargetMode::Live ? std::filesystem::path{}
                                                  : opts_.log_dir / "ownership-map.tsv",
            opts_.sources_dir, opts_.target_mode == TargetMode::Live)
{
}

/// @brief Checks once whether package writes can be captured in overlays.
///
/// @details Runs a tiny chroot command on the real layer layout and checks
/// that its write lands in the upper layer, not in the rootfs. Needs
/// bubblewrap 0.10+ (--overlay) and, for staged rootless builds, a kernel
/// that allows overlay mounts in user namespaces (5.11+).
///
/// @param submounts Separately layered in-root mount points.
/// @return True when overlay tracking works.
/// @throws std::runtime_error When the overlay method was requested
///         explicitly but does not work.
bool Executor::overlay_tracking_available(const std::vector<std::string> &submounts)
{
    if (overlay_supported_)
        return *overlay_supported_;
    OverlayStaging probe(overlay_staging_directory(opts_.rootfs_dir, "alfs:overlay-probe"),
                         opts_.rootfs_dir, submounts);
    const std::filesystem::path probe_file = ".alfs-overlay-probe";
    bool supported = false;
    std::string reason;
    try
    {
        probe.discard();
        probe.reset_layers();
        jail_.set_overlay_mounts(probe.mounts());
        std::filesystem::create_directories(opts_.log_dir);
        const std::filesystem::path probe_log = opts_.log_dir / "overlay-probe.log";
        {
            const std::ofstream truncate_log(probe_log, std::ios::trunc);
        }
        const int rc = jail_.run_in_context(core::ExecContext::ChrootRoot,
                                            "echo probe > /" + probe_file.string(), {},
                                            std::filesystem::path("/"), "", probe_log);
        jail_.set_overlay_mounts({});
        std::error_code error;
        const bool captured =
            std::filesystem::exists(probe.mounts().front().upper / probe_file, error);
        const bool leaked = std::filesystem::exists(opts_.rootfs_dir / probe_file, error);
        supported = rc == 0 && captured && !leaked;
        if (rc != 0)
            reason = "sandbox exit code " + std::to_string(rc) + ", see " + probe_log.string();
        else if (!captured || leaked)
            reason = "the write did not land in the overlay";
        if (leaked)
            std::filesystem::remove(opts_.rootfs_dir / probe_file, error);
    }
    catch (const std::exception &error)
    {
        jail_.set_overlay_mounts({});
        reason = error.what();
    }
    try
    {
        probe.discard();
    }
    catch (const std::exception &)
    {
        // Ignored: a probe left behind does not change the result.
    }
    if (!supported && opts_.tracking_method == TrackingMethod::Overlay)
        throw std::runtime_error("Overlay file tracking is unavailable: " + reason);
    if (supported)
        std::cout << "[TRACK] Capturing package installs in overlays\n";
    else
        std::cerr << "[WARN] Overlay file tracking is unavailable (" << reason
                  << "); comparing rootfs snapshots instead.\n";
    overlay_supported_ = supported;
    return supported;
}

/// @brief Warns about `keep_build_trees` entries that name no package of the plan.
/// @param plan Build plan to check.
/// @throws None.
void Executor::warn_unmatched_kept_trees(const core::BuildPlan &plan) const
{
    for (const std::string &entry : opts_.keep_build_trees)
    {
        const bool found =
            std::ranges::any_of(plan.execution_order, [&](const std::string &node_id)
                                { return keep_entry_matches(entry, plan.nodes.at(node_id)); });
        if (!found)
        {
            std::cerr << "[WARN] keep_build_trees entry '" << entry
                      << "' matches no package of the build plan\n";
        }
    }
}

namespace
{
/// @brief Refuses a plan for a 32-bit x86 system that this alfs-next cannot build.
///
/// @details Its chroot steps run 32-bit programs, which load only 32-bit preload
/// libraries (NamespaceJail::set_target_arch()); alfs-next builds them only when its
/// C compiler links 32-bit programs. A dry run runs nothing, so it needs none.
///
/// @param plan Build plan to check.
/// @param options Build options with the target mode and the dry-run flag.
/// @throws std::runtime_error For a live target, or when a library the plan needs is missing.
void check_target_architecture(const core::BuildPlan &plan, const BuildOptions &options)
{
    if (target_abi_for_arch(plan.target_arch) != TargetAbi::Ia32)
        return;
    if (options.target_mode == TargetMode::Live)
        throw std::runtime_error("Live mode installs into the running x86_64 system; this plan "
                                 "builds a 32-bit x86 system (target_arch " +
                                 plan.target_arch + ").");
    if (options.dry_run)
        return;
    const auto refuse = [&plan](std::string_view library)
    {
        return std::runtime_error(
            "This plan builds a 32-bit x86 system (target_arch " + plan.target_arch +
            "), but this alfs-next has no " + std::string(library) +
            ": it builds the 32-bit preload libraries only when its C compiler links 32-bit "
            "programs. Install gcc-multilib (Debian, Ubuntu) or the 32-bit glibc development "
            "files and build alfs-next again ('alfs-builder doctor --feature ia32' checks).");
    };
    if (ownership_recorder_path(TargetAbi::Ia32).empty())
        throw refuse(std::string("32-bit ownership recorder (") + kLib32Directory + "/" +
                     kOwnershipRecorderName + ")");
    // PER_LINUX32 reports i686; another machine name needs the shim.
    if (plan.target_arch != "i686" && machine_name_shim_path().empty())
        throw refuse(std::string("machine name shim (") + kLib32Directory + "/" +
                     kMachineNameShimName + "), which shows the build steps the machine " +
                     plan.target_arch);
}
} // namespace

/// @brief Checks a plan against the options and the target before anything runs.
///
/// @details Live mode also turns off exporting, the temporary snapshot, and
/// stripping, which make no sense on the running system.
///
/// @param plan Build plan to check.
/// @throws std::runtime_error If the plan cannot run with these options, or a directory the
///         build keeps across packages lies in the sources directory.
void Executor::validate_plan(const core::BuildPlan &plan)
{
    if (!opts_.break_at.empty() &&
        std::ranges::find(plan.execution_order, opts_.break_at) == plan.execution_order.end())
    {
        throw std::runtime_error("Breakpoint node '" + opts_.break_at +
                                 "' was not found in the build plan.");
    }
    if (opts_.offline)
    {
        // The network-isolated sandbox is the default; a needs_network node
        // would silently get the host network, so --offline refuses the plan.
        std::string online;
        for (const std::string &node_id : plan.execution_order)
        {
            const auto node = plan.nodes.find(node_id);
            if (node != plan.nodes.end() && node->second.needs_network)
            {
                if (!online.empty())
                {
                    online += ", ";
                }
                online += node_id;
            }
        }
        if (!online.empty())
        {
            throw std::runtime_error(
                "--offline refuses this plan: package(s) that need network access while "
                "building: " +
                online + ". Drop --offline to let them share the host network.");
        }
    }
    warn_unmatched_kept_trees(plan);
    check_directories_outside_sources(opts_);
    check_target_architecture(plan, opts_);
    if (opts_.target_mode == TargetMode::Staged && is_host_root_directory(opts_.rootfs_dir))
    {
        throw std::runtime_error(
            "Refusing to use the running system's / as a staged target; use live mode.");
    }
    if (opts_.target_mode == TargetMode::Live)
    {
        validate_live_plan(plan);
    }
    if (opts_.package_format != PackageFormat::None && !opts_.track_files)
    {
        throw std::runtime_error("Binary package export requires track_files to be enabled.");
    }
    if (!core::is_supported_profile(plan.profile))
    {
        throw std::runtime_error("Build plan contains unsupported profile '" + plan.profile + "'.");
    }
    const std::string expected_host_book =
        core::profile_uses_mlfs_base(plan.profile) ? "mlfs" : "lfs";
    if (plan.host_requirements_book != expected_host_book || plan.host_requirements_script.empty())
    {
        throw std::runtime_error("Build plan is missing the profile-matched host requirements "
                                 "script; regenerate the plan.");
    }
}

/// @brief Checks that a live-mode plan only installs add-on packages into `/`.
/// @param plan Build plan to check.
/// @throws std::runtime_error If the plan needs a staged target.
void Executor::validate_live_plan(const core::BuildPlan &plan)
{
    if (!is_host_root_directory(opts_.rootfs_dir))
    {
        throw std::runtime_error("Live mode only works on the running system (/).");
    }
    if (!opts_.skip_setup)
    {
        throw std::runtime_error(
            "Live mode installs add-on packages only; the base setup cannot run on /.");
    }
    if (std::ranges::any_of(plan.execution_order,
                            [&](const std::string &node_id)
                            {
                                const auto node = plan.nodes.find(node_id);
                                return node != plan.nodes.end() &&
                                       node->second.context == core::ExecContext::HostCrossUser;
                            }))
    {
        throw std::runtime_error("Live mode cannot run cross-toolchain (host) packages.");
    }
    // A live system is not archived, and stripping every binary of the
    // running system in place is not something to do implicitly.
    opts_.no_export = true;
    opts_.save_temp_system = false;
    if (opts_.strip_binaries)
    {
        std::cerr << "[WARN] --strip is ignored in live mode.\n";
        opts_.strip_binaries = false;
    }
}

/// @brief Executes a validated plan, preparing sources per package, and exporting rootfs.
///
/// @param plan Build plan to execute.
/// @return True when all required commands and artifact export succeed.
/// @throws std::runtime_error If plan validation or a required filesystem operation fails.
bool Executor::execute_plan(const core::BuildPlan &plan)
{
    // Files alfs-next writes into the rootfs itself (/etc/hosts, network
    // units, directories) get the modes the book's own commands get.
    const ScopedUmask target_umask(S_IWGRP | S_IWOTH);
    validate_plan(plan);
    // Chroot steps of a 32-bit x86 plan run as 32-bit programs (PER_LINUX32).
    jail_.set_target_arch(plan.target_arch);
    PlanRun run(*this, plan);
    return run.execute();
}

} // namespace alfs::runner
