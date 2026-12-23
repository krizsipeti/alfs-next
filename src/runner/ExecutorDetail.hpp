#pragma once

/// @file
/// @brief Internal declarations shared by the Executor*.cpp files; not installed.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/AccountSetup.hpp"
#include "alfs/runner/BuildProgress.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/Optimization.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{

/// @brief Helpers shared between the Executor implementation files.
namespace detail
{

/// @brief Shell line that sources the chroot's `/etc/profile.d` scripts.
///
/// @details The locale the book's `i18n.sh` sets for login shells is dropped
/// again: builds run in the C locale, so their output stays in English.
inline constexpr std::string_view kChrootProfileSource =
    "for _alfs_prof in /etc/profile.d/*.sh; do "
    "[ -r \"$_alfs_prof\" ] && . \"$_alfs_prof\"; done; unset LANG LANGUAGE ${!LC_@}";

/// @brief Records a successfully completed node in the target-resident database.
///
/// @param rootfs Target root filesystem containing the database.
/// @param database Mutable installed package state.
/// @param plan Build metadata associated with the installation.
/// @param node Completed package node.
/// @param node_hash Effective content hash used for this build.
/// @param explicit_install_packages User-requested package IDs.
/// @param preserve_timestamp Whether an existing record's install time should remain.
/// @throws std::runtime_error If timestamp creation or database persistence fails.
void record_installed_package(const std::filesystem::path &rootfs, InstalledDatabase &database,
                              const core::BuildPlan &plan, const core::PackageNode &node,
                              const std::string &node_hash,
                              const std::vector<std::string> &explicit_install_packages,
                              bool preserve_timestamp);

/// @brief Quotes a string as one shell argument using single quotes.
///
/// @param value Argument text to quote.
/// @return A shell-safe single-quoted representation of the argument.
/// @throws None.
std::string shell_quote(std::string_view value);

/// @brief Runs a package command from its extracted source tree and returns to sources.
///
/// @param command Package or setup command to execute.
/// @param source_dir Host path to the extracted source tree.
/// @param sources_dir Host path to the sources directory.
/// @param context Execution context controlling the in-sandbox paths.
/// @return A script that enters the source tree, runs the command, and returns to sources.
/// @throws None.
std::string command_in_source_tree(std::string_view command,
                                   const std::filesystem::path &source_dir,
                                   const std::filesystem::path &sources_dir,
                                   core::ExecContext context);

bool is_kernel_node(const core::PackageNode &node);

bool is_make_command(std::string_view command);

/// @brief Tells whether a context runs inside the target chroot.
/// @param context Execution context.
/// @return True for ChrootRoot and ChrootUnprivileged.
/// @throws None.
bool is_chroot_context(core::ExecContext context);

/// @brief How a package's own test suite is switched off when no tests run.
struct BuildTestSwitches
{
    /// @brief True with `test_level = "none"`: test suites are not even built.
    bool off = false;
    /// @brief `-D<name>=false|disabled` for the package's meson test options.
    std::vector<std::string> meson_flags;
};

/// @brief Reads the meson options that build or install a package's test suite.
///
/// @details Looks at `meson.options`, else `meson_options.txt`, at the top of
/// @p source_tree and picks the options named `tests`, `installed_tests`,
/// `installed-tests`, `install-tests`, `install_tests`, `build-tests`,
/// `build_tests`, `build-testsuite`, or `build_testsuite`: a boolean becomes
/// `-D<name>=false`, a feature `-D<name>=disabled`, a combo
/// `-D<name>=false` when `false` is one of its choices. Other names (such
/// as pipewire's `test`, a test plugin) are left alone.
/// @param source_tree Host path of the extracted source tree.
/// @return Flags in file order; empty without an options file.
/// @throws std::bad_alloc If the result cannot be stored.
std::vector<std::string> meson_test_switches(const std::filesystem::path &source_tree);

/// @brief Parses meson option declarations into test-switch flags.
/// @param options_text Contents of a meson options file.
/// @return Flags as meson_test_switches() describes.
/// @throws std::bad_alloc If the result cannot be stored.
std::vector<std::string> meson_test_switches_from_text(std::string_view options_text);

/// @brief Adds test-suite switches to every `meson setup` and configuring `cmake` call.
///
/// @details A meson flag is added only when the command does not set the
/// option itself (`-D<name>=` or `-D <name>=`); `cmake` gets
/// `-DBUILD_TESTING=OFF` unless it mentions `BUILD_TESTING`. Comments,
/// quotes, and here-documents stay as written.
/// @param command Shell command text.
/// @param meson_flags Flags from meson_test_switches().
/// @return Command that does not build the test suite.
/// @throws std::bad_alloc If the command cannot be grown.
std::string disable_build_tests(std::string command, const std::vector<std::string> &meson_flags);

/// @brief Returns the command as it runs: downloads staged offline, builds offline-wrapped,
///        and without the package's test suite when @p tests says so.
///
/// @param step Build step owning the command.
/// @param node Package node owning the step.
/// @param command Original command text.
/// @param tests Test-suite switches of the node.
/// @return Command text to execute or display.
/// @throws std::runtime_error If a grouped download cannot be staged offline.
std::string effective_command(const core::BuildStep &step, const core::PackageNode &node,
                              const std::string &command, const BuildTestSwitches &tests = {});

/// @brief Appends a command to a script on its own line.
/// @param script Script to extend.
/// @param command Command text.
/// @throws None.
void append_script(std::string &script, std::string_view command);

/// @brief Runs a script in a `set -e` subshell whose failure is ignored.
///
/// @details The subshell stops at its first failing command. It is not placed
/// in a tested context such as `|| true`, where Bash would ignore its
/// `set -e`; the caller's `errexit` is suspended around it instead.
///
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_script(const std::string &script);

/// @brief Wraps a failure-tolerant step for a shared shell session.
///
/// @details The step still runs in a `set -e` subshell so its first failing
/// command ends it without failing the package, but its exported variables
/// are written out on exit and sourced back into the parent session, so
/// later steps keep settings such as XORG_PREFIX.
///
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_session_script(const std::string &script);

/// @brief Makes a step restore the environment of earlier units and save its own.
///
/// @param script Step script, possibly starting with @ref kChrootProfileSource.
/// @param env_state_source Lines that source the saved environment file.
/// @return Subshell script that loads and saves the environment.
/// @throws None.
std::string persist_step_environment(const std::string &script,
                                     const std::string &env_state_source);

/// @brief Converts a string to lowercase using unsigned-character-safe classification.
///
/// @param value String to normalize.
/// @return Lowercase copy of the input.
std::string lowercase(std::string value);

/// @brief Selects the archive most likely to contain the package source tree.
///
/// @param node Package node whose primary source is being selected.
/// @param artifacts Non-patch archive candidates in package order.
/// @return Pointer to the best matching archive, or the first archive when no name matches.
/// @throws None.
const core::SourceArtifact *
select_primary_archive(const core::PackageNode &node,
                       const std::vector<core::SourceArtifact> &artifacts);

/// @brief Verifies, restores, or downloads only the artifacts needed by one package.
///
/// Existing files are checksum-verified, verified `source_cache_dir` entries are
/// copied in before the persistent download cache is consulted, and remaining
/// artifacts are fetched concurrently. Each download tries mirror prefixes from
/// `BuildOptions::mirrors` first and falls back to the recorded upstream URL.
///
/// @param node Package whose source artifacts must be prepared before sandbox execution.
/// @param options Normalized source, cache, and mirror settings for this build.
/// @return None.
/// @throws std::runtime_error If filenames are unsafe, checksums fail, or source
/// preparation fails.
void prepare_node_artifacts(const core::PackageNode &node, const BuildOptions &options);

/// @brief Tells why the sources directory cannot be used from the host.
///
/// @details A sources directory inside the rootfs is a directory build steps can replace:
/// chroot steps run as root with the rootfs as `/`. A symbolic link put there would lead
/// alfs-next's own work in it (downloads, the cleanup of stale trees, removing a finished
/// tree) onto the host, so every component from the rootfs down to the sources directory
/// must be a directory (core::open_directory_no_follow(), which creates nothing here). A
/// sources directory outside the rootfs is bound into the sandbox as a mount point, which
/// build steps cannot replace, and is not checked; a missing one is created later.
///
/// @param options Normalized build options.
/// @return Empty when the directory may be used, else the reason, followed by the advice to
///     keep the sources outside the rootfs with `--sources`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string sources_directory_problem(const BuildOptions &options);

/// @brief Creates missing Chapter 9-10 files and applies configured systemd network values.
///
/// @param rootfs Target root filesystem being prepared.
/// @param plan Plan containing system identity and network settings.
/// @return None.
/// @throws std::runtime_error If configuration values are unsafe or files cannot be written.
void write_system_configuration(const std::filesystem::path &rootfs, const core::BuildPlan &plan);

/// @brief Packages rootfs and rewrites archive owners from the rootless ownership map.
///
/// @param plan Build metadata embedded in the resulting archive.
/// @param rootfs Target root filesystem to package.
/// @param output_file Destination compressed tar archive.
/// @param log_dir Logs directory of the build, read for the ownership map only when the rootfs
///        has none (see recorded_ownership()).
/// @return None.
/// @throws std::runtime_error If tar creation, ownership rewriting, or compression fails.
void export_rootfs(const core::BuildPlan &plan, const std::filesystem::path &rootfs,
                   const std::filesystem::path &output_file, const std::filesystem::path &log_dir);

/// @brief Reads every row of the ownership map of a rootfs (the last row of a path wins).
///
/// @details The rootfs's own map (`var/lib/alfs/ownership-map.tsv`) when it has one, read
/// inside the rootfs. A rootfs built before alfs-next kept the map there has it in its build's
/// logs directory: then require_ownership_logs() checks @p log_dir and
/// `<log_dir>/ownership-map.tsv` is read (an empty @p log_dir gives no rows).
///
/// @param rootfs Target root filesystem.
/// @param log_dir Logs directory of the build; read only when the rootfs has no map.
/// @return Owners keyed by normalized absolute in-chroot path; rows with `..` are dropped.
/// @throws std::runtime_error If a row is malformed (not three fields, an ID that is not a
///         whole decimal number or out of the uid_t/gid_t range), a map cannot be read, or the
///         logs directory is refused.
[[nodiscard]] std::map<std::string, ArchiveOwnership>
recorded_ownership(const std::filesystem::path &rootfs, const std::filesystem::path &log_dir);

/// @brief Loads the recorded owners of the rootfs paths that still exist.
///
/// @details The rows come from recorded_ownership(). Parent directories are resolved inside
/// @p rootfs as the chroot sees them (an absolute link restarts at the rootfs root), and an
/// entry is kept under that real path; paths that vanished or whose parent became a file are
/// dropped.
///
/// @param rootfs Target root filesystem used to drop stale entries.
/// @param log_dir Logs directory of the build; read only when the rootfs has no map.
/// @return Owners keyed by absolute in-chroot path (`/etc/shadow`); sources and `/tmp` are
///         left out.
/// @throws std::runtime_error As recorded_ownership(), or if a path cannot be inspected.
[[nodiscard]] std::map<std::string, ArchiveOwnership>
rootfs_ownership(const std::filesystem::path &rootfs, const std::filesystem::path &log_dir);

/// @brief Refuses a logs directory that cannot give the owners a rootless build recorded.
///
/// @details Only a rootfs without its own ownership map needs it: one built before alfs-next
/// kept the map in `var/lib/alfs`. recorded_ownership() and `image` (before its dry run
/// returns) call it before reading `<log_dir>/ownership-map.tsv`. Without the map every file
/// gets root as owner, which is right only when the build's chroot steps recorded none; such a
/// build's logs directory still holds its `build-state.json`.
///
/// @param log_dir Logs directory expected to hold `ownership-map.tsv`; empty reads no map.
/// @param rootfs Root filesystem whose owners the map records.
/// @throws std::runtime_error If @p rootfs has no ownership map and @p log_dir holds neither
///         `ownership-map.tsv` nor `build-state.json` while @p rootfs holds
///         `var/lib/alfs/installed.json` (a rootfs alfs-next built), or one of these files
///         cannot be inspected.
void require_ownership_logs(const std::filesystem::path &log_dir,
                            const std::filesystem::path &rootfs);

} // namespace detail

/// @brief Per-node state of one `execute_plan` run.
struct Executor::NodeRun
{
    /// @brief Creates the state for one plan node.
    /// @param id Plan node identifier.
    /// @param plan_node Plan node.
    NodeRun(const std::string &id, const core::PackageNode &plan_node)
        : node_id(id)
        , node(plan_node)
    {
    }

    /// @brief Node with optimization flags applied, as hashed and executed.
    /// @return Optimized copy when flags apply, otherwise the plan node.
    [[nodiscard]] const core::PackageNode &effective() const
    {
        return optimized ? *optimized : node;
    }

    const std::string &node_id;
    const core::PackageNode &node;
    std::optional<core::PackageNode> optimized;
    bool kernel_node = false;
    bool run_tests = false;
    /// @brief Environment preamble of the node, or the plan's cross-toolchain one.
    std::string env_preamble;
    /// @brief Preamble that is part of the node hash (HostCrossUser only).
    std::string inherited_env;
    std::string node_hash;

    bool has_saved_state = false;
    nlohmann::json previous_state;
    bool dependency_rebuilt = false;
    bool tests_newly_enabled = false;
    bool force_reinstall = false;
    bool unchanged_completed = false;

    bool has_package_units = false;
    bool has_resume_units = false;
    /// @brief Checkpoint entry written while the node builds.
    nlohmann::json state;
    /// @brief First step that has to run; earlier resume units are complete.
    std::size_t first_invalid_step = 0;
    const core::SourceArtifact *primary_archive = nullptr;

    // Set while the node is installed for real.
    std::chrono::steady_clock::time_point start;
    std::uintmax_t rootfs_bytes_before = 0;
    /// @brief Rootfs size measured after the node, for the `package_finished` event.
    std::uintmax_t rootfs_bytes_after = 0;
    /// @brief Largest peak RSS (KiB) of the node's sandbox runs so far.
    std::int64_t peak_rss_kb = 0;
    std::filesystem::path package_log_path;
    /// @brief Why the source tree could not be prepared (extraction, kernel config); empty
    ///        otherwise. Reported as a `sources` failure of the node.
    std::string source_tree_error;
    std::filesystem::path workdir;
    std::map<std::string, std::string> env;
    std::optional<std::filesystem::path> extracted_source_dir;
    /// @brief Test-suite switches applied to the node's build commands.
    detail::BuildTestSwitches test_switches;
    /// @brief Estimated size of a tree built in RAM, kept out of the jobs' memory; else 0.
    std::int64_t ram_tree_kb = 0;
    bool kernel_configuration_applied = false;
    std::optional<RootfsSnapshot> before_snapshot;
    std::optional<OverlayStaging> overlay_staging;
};

/// @brief One run of `execute_plan`: the shared state and its phases.
///
/// @details The phases run in order: host requirements, target preparation
/// (Chapter 4 bootstrap), the package loop (per node: chroot setup, system
/// configuration, resume decision, then dry-run listing or installation),
/// and finishing (strip, export).
class Executor::PlanRun
{
public:
    /// @brief Loads the checkpoint and installed database for a validated plan.
    ///
    /// @param executor Executor whose options and sandbox are used.
    /// @param plan Validated build plan.
    /// @throws std::runtime_error If the kernel config, checkpoint, or
    ///         optimization blacklist is invalid.
    PlanRun(Executor &executor, const core::BuildPlan &plan);

    /// @brief Runs every phase.
    /// @return True when all build steps and the final export succeed.
    /// @throws std::runtime_error If a required filesystem operation fails.
    bool execute();

private:
    /// @brief Result of building one plan node.
    enum class NodeOutcome
    {
        Continue,
        Break,
        Failed
    };

    bool check_host_requirements();
    bool prepare_target();
    NodeOutcome build_node(const std::string &node_id);
    bool prepare_chroot_stage();
    void prepare_system_configuration();
    /// @brief Checks that the checkpoint's system configuration matches the plan.
    ///
    /// @details With `BuildOptions::accept_system_config`, changed inputs are stored in the
    /// checkpoint as reconciled (unless a dry run) instead of stopping the build; no file is
    /// rewritten either way.
    ///
    /// @throws std::runtime_error If the inputs changed without the flag, or an input cannot be
    ///         read or the checkpoint cannot be written.
    void accept_or_require_system_configuration();
    bool apply_accounts(AccountPass pass);
    bool run_account_script(const std::string &script);
    bool users_pass_before(const core::PackageNode &node);
    void evaluate_node(NodeRun &run) const;
    static void start_node_state(NodeRun &run);
    void print_dry_run_node(const NodeRun &run) const;
    void stage_kernel_firmware(const NodeRun &run, bool dry_run) const;
    bool install_node(NodeRun &run);
    void start_package(NodeRun &run) const;
    bool build_and_record(NodeRun &run, const std::filesystem::path &previous_manifest_path,
                          const std::optional<PackageManifest> &replaced_manifest);
    std::optional<PackageManifest> finish_tree_and_tracking(NodeRun &run);
    void commit_manifest(NodeRun &run, PackageManifest &manifest,
                         const std::filesystem::path &previous_manifest_path,
                         const std::optional<PackageManifest> &replaced_manifest) const;
    void complete_node(NodeRun &run);
    /// @brief Verifies, restores, or downloads a node's sources; a failure fails the node.
    /// @param run Node state; its package log receives the failure.
    /// @return False when the sources could not be prepared.
    /// @throws std::runtime_error If the package log or checkpoint cannot be written.
    bool prepare_sources(NodeRun &run);
    void begin_file_tracking(NodeRun &run);
    void prepare_source_tree(NodeRun &run) const;
    /// @brief Fails a node whose source tree cannot be prepared or cleaned up.
    ///
    /// @details Like a failed command: the reason goes to the package log and the terminal,
    /// the checkpoint says failed (never left at "building"), and build_node gives the node's
    /// `package_failed` event `"phase": "sources"` and the error.
    ///
    /// @param run Node state; receives the reason.
    /// @param what What failed; the node ID follows it in the messages.
    /// @param reason Why it failed.
    /// @throws std::runtime_error If the checkpoint cannot be written.
    void fail_source_tree(NodeRun &run, std::string_view what, std::string reason);
    void set_test_switches(NodeRun &run) const;
    /// @brief Finds the tree an interrupted build of the node left, to resume in it.
    /// @param run Node state.
    /// @return The tree, or nothing when the node starts from its first step or none is left.
    /// @throws None.
    [[nodiscard]] std::optional<std::filesystem::path>
    resumable_source_tree(const NodeRun &run) const;
    /// @brief Decides where the node's tree is built and reports why.
    /// @param run Node state; receives the RAM share of the tree.
    /// @return Location of the tree.
    /// @throws None.
    BuildTreeLocation decide_build_tree(NodeRun &run) const;
    /// @brief Returns the directory a location extracts trees into, without stale trees.
    /// @param location Chosen location.
    /// @return The sources directory, or the RAM or fast disk tree directory.
    /// @throws std::runtime_error If a directory cannot be created or cleaned.
    [[nodiscard]] std::filesystem::path build_tree_root(BuildTreeLocation location) const;
    /// @brief Records the node's tree and binds it in the sandbox when it is outside sources.
    /// @param run Node state with the extracted tree.
    /// @throws None.
    void mount_build_tree(NodeRun &run) const;
    /// @brief Records the size of the node's tree for the next placement decision.
    /// @param run Node state with the extracted tree.
    /// @throws None.
    static void record_build_tree_size(NodeRun &run);
    /// @brief Removes the node's tree and, for a tree outside sources, its mount point.
    /// @param run Node state with the extracted tree.
    /// @throws std::runtime_error If the tree cannot be removed.
    void remove_source_tree(const NodeRun &run) const;
    void set_job_environment(NodeRun &run) const;
    std::string compose_step_script(NodeRun &run, const core::BuildStep &step) const;
    bool run_package_session(NodeRun &run);
    bool run_resume_units(NodeRun &run, bool persist_environment);
    /// @brief Shows the step a node runs now on the progress display.
    /// @param step_index Index of the step in the node.
    /// @param step_count Number of steps of the node.
    /// @param step Step about to run.
    /// @throws None.
    void report_step(std::size_t step_index, std::size_t step_count, const core::BuildStep &step);
    std::optional<PackageManifest> finish_file_tracking(NodeRun &run);
    [[nodiscard]] bool keeps_build_tree(const NodeRun &run) const;
    void keep_source_tree(const NodeRun &run, std::optional<PackageManifest> &manifest) const;
    void store_manifest(const NodeRun &run, const PackageManifest &manifest,
                        const std::filesystem::path &previous_manifest_path) const;
    std::int64_t record_package_metrics(NodeRun &run) const;
    static void record_peak_memory(NodeRun &run);
    void persist_node_state(const NodeRun &run);
    void persist_unit(NodeRun &run, const core::BuildStep &step, const std::string &status);
    void save_progress();
    bool finish();
    void emit_build_started() const;
    static void emit_package_started(const NodeRun &run);
    void record_node_result(const NodeRun &run, std::string_view event);
    void emit_node_result();
    void stop_run(const std::string &next_node_id, std::string_view reason);
    bool run_package_loop();

    Executor &executor_;
    BuildOptions &opts_;
    NamespaceJail &jail_;
    const core::BuildPlan &plan_;
    std::optional<std::filesystem::path> configured_kernel_;
    std::filesystem::path checkpoint_path_;
    BuildCheckpoint progress_;
    InstalledDatabase installed_database_;
    SnapshotScope snapshot_scope_{};
    /// @brief Separately mounted system trees below the rootfs that get overlays too.
    std::vector<std::string> overlay_submounts_;
    std::optional<OptimizationPolicy> optimization_policy_;
    /// @brief Whether the sources directory and fast disk were benchmarked (auto placement).
    mutable bool tree_storage_measured_ = false;
    /// @brief Whether the missing fast disk directory was already reported.
    mutable bool fast_disk_missing_reported_ = false;
    mutable std::optional<StorageSpeed> sources_speed_;
    mutable std::optional<StorageSpeed> disk_speed_;
    std::string effective_test_level_;
    bool dry_run_chroot_setup_logged_ = false;
    /// @brief Set when the loop ended at a breakpoint (`--break-at` or a stop after a package).
    bool stopped_early_ = false;
    /// @brief Whether the users pass was considered in this run (before the first add-on node).
    bool users_pass_checked_ = false;
    std::set<std::string> rebuilt_nodes_;
    /// @brief Progress tracking of this run (silent for dry runs); writes `progress` events.
    std::optional<BuildProgress> progress_display_;
    /// @brief `package_finished`, `package_failed`, or `package_skipped` event of the node being
    ///        processed, written after the progress tracking counted the node.
    nlohmann::json node_result_;
};

} // namespace alfs::runner
