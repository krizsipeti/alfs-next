#pragma once
#include "alfs/core/Accounts.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/FirmwareSettings.hpp"
#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace alfs::runner
{
/// @brief Stores build paths and incremental execution options.
struct BuildOptions
{
    std::filesystem::path rootfs_dir = "/mnt/lfs";
    /// @brief Staged target tree (rootless) or the running system itself.
    TargetMode target_mode = TargetMode::Staged;
    std::filesystem::path sources_dir = "/mnt/lfs/sources";
    std::filesystem::path output_file = "./alfs-rootfs.tar.zst";
    std::filesystem::path log_dir = "./logs";
    /// @brief Optional persistent directory for downloaded source artifacts.
    std::filesystem::path cache_dir;
    /// @brief Optional host directory of prefetched sources checked before downloads.
    std::filesystem::path source_cache_dir;
    /// @brief Original URL prefixes mapped to replacement mirror prefixes.
    std::map<std::string, std::string> mirrors;
    /// @brief Release tags and expected digests of the kernel's built-in firmware (`[firmware]`).
    core::FirmwareSettings firmware;
    /// @brief Extra download attempts after a transient failure.
    int download_retries = 4;
    /// @brief Seconds a download may spend connecting to a server.
    long download_timeout = 30;
    /// @brief Also accepts `file://` source and mirror URLs, which tests use for local fixtures.
    ///
    /// Otherwise only `http://`, `https://`, and `ftp://` are downloaded, like
    /// `prefetch`; a redirect never leads to another scheme either way.
    bool allow_file_urls = false;
    /// @brief Seconds to wait before trying every URL of a source again after all failed.
    ///
    /// The third and last round waits three times as long. Rounds need
    /// `download_retries` above zero and an HTTP(S) URL.
    long download_round_wait = 30;
    /// @brief Packages (node IDs or names) whose build tree is moved to /usr/src after a build.
    std::vector<std::string> keep_build_trees;
    int jobs = 4;
    /// @brief Lowers the job count of each package so that its compiler jobs fit in memory.
    ///
    /// `jobs` is then the upper limit; `choose_package_jobs` (HostResources.hpp)
    /// decides from the usable processors and memory when the package starts.
    bool adaptive_jobs = false;
    /// @brief Memory kept free for the host while `adaptive_jobs` chooses, in MiB.
    std::int64_t memory_reserve_mb = 2048;
    /// @brief Where package trees are extracted and built (BuildTreePlacement.hpp).
    ///
    /// Trees outside the sources directory are bound at their usual
    /// `/sources/<name>` path in the sandbox; the memory reserve also applies.
    BuildTreePlacement build_tree_placement = BuildTreePlacement::Sources;
    /// @brief Fast disk directory for `disk` and `auto` placement; empty when there is none.
    std::filesystem::path build_tree_dir;
    /// @brief RAM filesystem for `ram` and `auto` placement.
    std::filesystem::path ram_tree_dir = "/dev/shm";
    /// @brief Package test selection: none, critical toolchain packages, or all packages.
    std::string test_level = "none";
    /// @brief Legacy shorthand retained for callers that enable all package tests.
    bool run_tests = false;
    bool dry_run = false;
    /// @brief Rejects a plan whose packages need network access while building.
    ///
    /// The sandbox is network-isolated except for packages whose book page
    /// says an Internet connection is needed for building (`needs_network`,
    /// printed as `[NET]` when such a package starts). With this option,
    /// `execute_plan` refuses such a plan before anything runs instead of
    /// granting those steps the host network, so an offline build is
    /// enforceable rather than assumed (the `--offline` flag of `build` and
    /// `add`).
    bool offline = false;
    /// @brief Streams captured package command output to the terminal.
    bool verbose = false;
    bool resume = false;
    /// @brief Records changed system configuration inputs as reconciled when resuming.
    ///
    /// A resumed build whose Chapters 9-10 files were written from other inputs stops until the
    /// operator has updated the target's /etc by hand; with this flag
    /// (`--accept-system-config`) it stores the current inputs in the checkpoint instead and
    /// goes on, rewriting no file.
    bool accept_system_config = false;
    bool cascade_rebuild = true;
    /// @brief Removes obsolete .la files after successful chroot-context packages.
    bool del_la_files = false;
    /// @brief Strips debug symbols from binaries and libraries after all packages build.
    bool strip_binaries = false;
    /// @brief Saves a rootfs archive immediately after Chapter 7 setup completes.
    bool save_temp_system = false;
    /// @brief Destination path for the temporary Chapter 7 rootfs snapshot.
    std::filesystem::path temp_system_output = "./alfs-temp-system.tar.zst";
    /// @brief Records per-package installed file manifests.
    bool track_files = true;
    /// @brief How installed files are tracked (overlay capture or snapshots).
    TrackingMethod tracking_method = TrackingMethod::Auto;
    /// @brief Binary package format to export after chroot package builds.
    PackageFormat package_format = PackageFormat::None;
    /// @brief Output directory for generated binary packages.
    std::filesystem::path package_dir = "./packages";
    /// @brief C compiler optimization flags for eligible chroot packages.
    std::string cflags;
    /// @brief C++ compiler optimization flags for eligible chroot packages.
    std::string cxxflags;
    /// @brief Linker optimization flags for eligible chroot packages.
    std::string ldflags;
    /// @brief Rust compiler optimization flags for eligible chroot packages.
    std::string rustflags;
    /// @brief TOML file listing packages that must use upstream default flags.
    std::filesystem::path opt_blacklist_path = "rules/opt_blacklist.toml";
    /// @brief Optional package node to stop before, preserving resumable progress.
    std::string break_at;
    /// @brief Package nodes explicitly requested for installation by the caller.
    std::vector<std::string> explicit_install_packages;
    /// @brief Package nodes that must rebuild even when a checkpoint is unchanged.
    std::vector<std::string> reinstall_packages;
    /// @brief Reuses an existing system and skips host, Chapter 4, and Chapter 7 setup.
    bool skip_setup = false;
    /// @brief Skips regenerating the final rootfs archive after the package loop.
    bool no_export = false;
    /// @brief Root password and `[[users]]` applied after the package loop; empty skips the step.
    core::AccountSettings accounts;
};

/// @brief Executes a build plan in isolated package and system environments.
class Executor
{
public:
    /// @brief Creates an executor with normalized build paths.
    ///
    /// @param opts Build paths and execution options.
    explicit Executor(BuildOptions opts);

    /// @brief Validates and executes the plan, resumes checkpoints, and exports the artifact.
    ///
    /// @param plan Build plan to execute.
    /// @return True when all build steps and the final export succeed.
    /// @throws std::runtime_error If the plan, checkpoint, or filesystem operation is invalid.
    bool execute_plan(const core::BuildPlan &plan);

private:
    /// @brief One `execute_plan` run (defined in Executor.cpp).
    class PlanRun;
    /// @brief Per-node state of a run (defined in Executor.cpp).
    struct NodeRun;

    void validate_plan(const core::BuildPlan &plan);
    void validate_live_plan(const core::BuildPlan &plan);
    void warn_unmatched_kept_trees(const core::BuildPlan &plan) const;
    bool overlay_tracking_available(const std::vector<std::string> &submounts);

    BuildOptions opts_;
    NamespaceJail jail_;
    std::optional<bool> overlay_supported_;
};
} // namespace alfs::runner
