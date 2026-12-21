#pragma once
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/Executor.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Determines whether the selected test level runs a node's test steps.
///
/// @param node Package whose book and XML identifier are inspected.
/// @param test_level Test selection: none, critical, or all.
/// @return True when test commands should run for the package node.
/// @throws std::runtime_error If test_level is not a supported value.
[[nodiscard]] bool should_run_tests_for_node(const core::PackageNode &node,
                                             std::string_view test_level);

/// @brief Schema version that `build` writes to `logs/build-state.json`.
///
/// @details Version 8 adds the optional per-package `peak_rss_kb`; version 7
/// checkpoints (without it) are still read.
inline constexpr int kBuildCheckpointVersion = 8;

/// @brief Oldest checkpoint schema version that is still read.
inline constexpr int kOldestBuildCheckpointVersion = 7;

/// @brief Captures system-file settings and the explicit fstab content digest.
/// @param plan Plan whose system configuration will be written.
/// @return Comparable JSON snapshot, excluding kernel-only settings.
/// @throws std::runtime_error If an external input cannot be read.
[[nodiscard]] nlohmann::json system_configuration_inputs(const core::BuildPlan &plan);

/// @brief Assesses saved inputs without preventing inspection of a blocked build.
/// @param saved Previously applied inputs (null for legacy checkpoints).
/// @param current Current configuration inputs.
/// @return Empty if current, otherwise the required reconciliation instructions.
[[nodiscard]] std::string system_configuration_reconciliation(const nlohmann::json &saved,
                                                              const nlohmann::json &current);

/// @brief Refuses stale completed configuration until the operator reconciles and acknowledges it.
/// @param saved Previously applied inputs (null for legacy checkpoints).
/// @param current Current configuration inputs.
/// @throws std::runtime_error If the snapshots differ.
void require_current_system_configuration(const nlohmann::json &saved,
                                          const nlohmann::json &current);

/// @brief Holds the validated schema-v8 (or v7) checkpoint shared by execution and inspection.
struct BuildCheckpoint
{
    bool exists = false;
    bool host_requirements_passed = false;
    bool bootstrap_completed = false;
    bool chroot_setup_completed = false;
    bool system_config_completed = false;
    /// @brief Settings and external content digests last applied (null in legacy checkpoints).
    nlohmann::json system_config_inputs;
    /// @brief Whether the configured temporary Chapter 7 system archive was exported.
    bool temp_system_saved = false;
    /// @brief `account_settings_hash` of the accounts last applied; empty when none were.
    std::string accounts_hash;
    /// @brief `account_settings_hash` of the users pass before the first add-on package.
    std::string accounts_users_hash;
    nlohmann::json packages = nlohmann::json::object();
};

/// @brief Describes the action the executor would take for one build-plan node.
enum class BuildNodeAction
{
    Skip,
    Build,
    Rebuild
};

/// @brief Reports a node action, explanation, and any grouped-recipe progress.
struct BuildNodeStatus
{
    std::string node_id;
    std::string name;
    BuildNodeAction action = BuildNodeAction::Build;
    std::vector<std::string> reasons;
    bool has_resume_units = false;
    std::size_t completed_units = 0;
    std::size_t total_units = 0;
};

/// @brief Summarizes checkpoint state and the resume preview for a complete plan.
struct BuildStatusReport
{
    std::string distro_name;
    std::string profile;
    std::string target_arch;
    std::string init_system;
    bool checkpoint_exists = false;
    bool host_requirements_passed = false;
    bool bootstrap_completed = false;
    bool chroot_setup_completed = false;
    bool system_config_completed = false;
    /// @brief Nonempty when resume is blocked; package predictions are then unavailable.
    std::string system_config_reconciliation;
    std::size_t total = 0;
    std::size_t skip_count = 0;
    std::size_t build_count = 0;
    std::size_t rebuild_count = 0;
    double total_estimated_sbu = 0.0;
    double remaining_estimated_sbu = 0.0;
    /// @brief Total estimated installed disk space for the plan, in megabytes.
    double total_estimated_disk_mb = 0.0;
    /// @brief Estimated installed disk space remaining for non-skipped nodes, in megabytes.
    double remaining_estimated_disk_mb = 0.0;
    std::string next_node_id;
    std::vector<BuildNodeStatus> nodes;
};

/// @brief Normalizes build paths using the executor's rootfs and sources rules.
///
/// @details The rootfs, the sources directory, and the build tree directories
/// (`build_tree_dir`, `ram_tree_dir`) also have their symbolic links resolved,
/// because libarchive refuses to extract through a link anywhere in the
/// destination path. The part of a path inside the rootfs, where build steps
/// can plant links, stays as written, except in live mode.
///
/// @param opts Build options whose paths may be relative or use default sources.
/// @return Copy of the options with absolute, normalized paths.
/// @throws std::filesystem::filesystem_error If path normalization fails.
[[nodiscard]] BuildOptions normalize_build_options(BuildOptions opts);

/// @brief Loads and validates an optional schema-v8 (or v7) checkpoint for an environment.
///
/// @param checkpoint_path Path to logs/build-state.json.
/// @param rootfs Target root filesystem used by the build.
/// @param sources Directory containing source files.
/// @param plan Global profile, architecture, and init-system settings.
/// @return Validated checkpoint data, or default empty state when no file exists.
/// @throws std::runtime_error If the checkpoint is unreadable, invalid, or mismatched.
[[nodiscard]] BuildCheckpoint load_build_checkpoint(const std::filesystem::path &checkpoint_path,
                                                    const std::filesystem::path &rootfs,
                                                    const std::filesystem::path &sources,
                                                    const core::BuildPlan &plan);

/// @brief Inspects checkpoint state and predicts each node's resume action.
///
/// @param plan Build plan to inspect in execution order.
/// @param opts Rootfs, sources, logs, test, and cascade options for the preview.
/// @return Structured build progress and resume-action report.
/// @throws std::runtime_error If a checkpoint is invalid or belongs to another environment.
[[nodiscard]] BuildStatusReport inspect_build_status(const core::BuildPlan &plan,
                                                     const BuildOptions &opts);

/// @brief Creates the filename component `build` uses for a package identifier.
/// @param node_id Package node identifier, such as `lfs:binutils-pass1`.
/// @return The identifier with every character other than letters, digits, `-`, and `_`
///         replaced by `-`; `package` when it is empty.
/// @throws None.
[[nodiscard]] std::string package_file_id(std::string_view node_id);

/// @brief Returns the log file `build` writes for one package.
/// @param log_dir Build log directory (`--logs`).
/// @param node_id Package node identifier.
/// @return `<log_dir>/packages/<package_file_id>.log`.
/// @throws None.
[[nodiscard]] std::filesystem::path package_log_path(const std::filesystem::path &log_dir,
                                                     std::string_view node_id);

/// @brief Formats a build-status report for terminal output.
///
/// @param report Status report produced by inspect_build_status.
/// @param verbose Whether to include every skipped node.
/// @return Human-readable status summary and node table.
/// @throws std::runtime_error If the output stream formatting fails.
[[nodiscard]] std::string format_build_status(const BuildStatusReport &report,
                                              bool verbose = false);
} // namespace alfs::runner
