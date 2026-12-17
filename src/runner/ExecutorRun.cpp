#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/AccountSetup.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/KernelFirmware.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Atomically saves setup and package-level build state.
///
/// @param checkpoint_path Path to the JSON state file.
/// @param rootfs Target root filesystem used by the build.
/// @param sources Directory containing source files.
/// @param plan Global plan settings identifying this checkpoint.
/// @param progress Build state to persist.
/// @throws std::runtime_error If the checkpoint cannot be written or replaced atomically.
void save_build_progress(const std::filesystem::path &checkpoint_path,
                         const std::filesystem::path &rootfs, const std::filesystem::path &sources,
                         const core::BuildPlan &plan, const BuildCheckpoint &progress)
{
    const auto temporary_path =
        checkpoint_path.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid()));
    std::ofstream output(temporary_path, std::ios::trunc);
    if (!output)
        throw std::runtime_error("Cannot write build checkpoint: " + temporary_path);

    const nlohmann::json checkpoint = {
        {"version", kBuildCheckpointVersion},
        {"rootfs", rootfs.string()},
        {"sources", sources.string()},
        {"profile", plan.profile},
        {"target_arch", plan.target_arch},
        {"init_system", plan.init_system},
        {"host_requirements_passed", progress.host_requirements_passed},
        {"bootstrap_completed", progress.bootstrap_completed},
        {"chroot_setup_completed", progress.chroot_setup_completed},
        {"system_config_completed", progress.system_config_completed},
        {"temp_system_saved", progress.temp_system_saved},
        {"accounts_hash", progress.accounts_hash},
        {"accounts_users_hash", progress.accounts_users_hash},
        {"packages", progress.packages}};
    output << checkpoint.dump(2) << '\n';
    output.close();
    if (!output)
    {
        std::error_code ec;
        std::filesystem::remove(temporary_path, ec);
        throw std::runtime_error("Failed while writing build checkpoint: " + temporary_path);
    }

    std::error_code ec;
    std::filesystem::rename(temporary_path, checkpoint_path, ec);
    if (ec)
    {
        std::error_code cleanup_error;
        std::filesystem::remove(temporary_path, cleanup_error);
        throw std::runtime_error("Unable to update build checkpoint: " + ec.message());
    }
}

/// @brief In-chroot path of the list of files the final strip pass changed.
///
/// @details The strip script appends each file it rewrote, NUL-terminated,
/// so their manifest digests can be refreshed afterwards. It lives under
/// /var/lib/alfs, which file tracking never records.
constexpr std::string_view kStrippedFilesList = "/var/lib/alfs/.alfs-stripped-files";

/// @brief Builds the chroot shell routine for safe final debug-symbol stripping.
///
/// @details Every file is stripped through a same-directory copy, so running
/// programs and the shell itself keep their old inode. alfs-next's own
/// `.alfs-*` files (such as the chown shim bind-mounted into /usr/lib) are
/// skipped, and a file that cannot be replaced is reported and kept. A file `strip` cannot
/// handle (a GNU ld script such as glibc's libm.a or libc.so, or any other
/// non-ELF file) is left alone instead of failing the build. Like the LFS
/// book, the C runtime and the libraries debuggers and Valgrind look into
/// keep their symbol tables (`--strip-debug` only). Each file that was
/// replaced is listed in @ref kStrippedFilesList.
///
/// @return Bash commands that preserve active files through same-directory replacement.
/// @throws None.
std::string make_debug_symbol_strip_script()
{
    return std::string("_alfs_strip_list='") + std::string(kStrippedFilesList) + "'\n" + R"alfs(
if ! command -v strip >/dev/null 2>&1; then
    printf '%s\n' '[WARN] strip is unavailable inside the chroot; skipping debug-symbol stripping.' >&2
    exit 0
fi

_alfs_strip_copy_and_replace() {
    local _alfs_target="$1"
    local _alfs_mode="$2"
    local _alfs_temporary="${_alfs_target}.alfs-strip.$$"
    if ! cp -p -- "$_alfs_target" "$_alfs_temporary"; then
        rm -f -- "$_alfs_temporary"
        return 1
    fi
    if ! strip "$_alfs_mode" -- "$_alfs_temporary" >/dev/null 2>&1; then
        rm -f -- "$_alfs_temporary"
        return 0
    fi
    if mv -f -- "$_alfs_temporary" "$_alfs_target"; then
        printf '%s\0' "$_alfs_target" >> "$_alfs_strip_list"
    else
        rm -f -- "$_alfs_temporary"
        printf '%s\n' "[WARN] Unable to replace $_alfs_target with its stripped copy; left as is." >&2
    fi
}

for _alfs_directory in /usr/lib /usr/lib32 /usr/libx32 /lib /lib64; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        _alfs_strip_copy_and_replace "$_alfs_file" --strip-debug
    done < <(find "$_alfs_directory" -type f -name '*.a' ! -name '*_g.a' ! -name '*.alfs-strip.*' ! -name '.alfs-*' -print0)
done

for _alfs_directory in /usr/lib /usr/lib32 /usr/libx32 /lib /lib64; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        case "${_alfs_file##*/}" in
            ld-linux*.so* | libc.so.* | libthread_db.so.* | libquadmath.so.* | \
                libstdc++.so.* | libitm.so.* | libatomic.so.*)
                _alfs_strip_copy_and_replace "$_alfs_file" --strip-debug ;;
            *)
                _alfs_strip_copy_and_replace "$_alfs_file" --strip-unneeded ;;
        esac
    done < <(find "$_alfs_directory" -type f -name '*.so*' ! -name '*.alfs-strip.*' ! -name '.alfs-*' -print0)
done

for _alfs_directory in /usr/bin /usr/sbin /bin /sbin; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        _alfs_strip_copy_and_replace "$_alfs_file" --strip-unneeded
    done < <(find "$_alfs_directory" -type f -perm /111 ! -name '*.alfs-strip.*' ! -name '.alfs-*' -print0)
done
)alfs";
}

/// @brief Reads the NUL-separated list the strip script wrote, then deletes it.
/// @param list Host path of the list.
/// @return In-chroot paths of the stripped files.
/// @throws None.
std::set<std::string> take_stripped_files(const std::filesystem::path &list)
{
    std::set<std::string> paths;
    std::ifstream input(list, std::ios::binary);
    std::string path;
    while (std::getline(input, path, '\0'))
    {
        if (!path.empty())
            paths.insert(std::filesystem::path(path).lexically_normal().generic_string());
    }
    input.close();
    std::error_code ec;
    std::filesystem::remove(list, ec);
    return paths;
}

/// @brief Describes the configured accounts for the build output.
/// @param accounts Settings.
/// @return Such as `the root password and 2 user(s)`.
/// @throws None.
std::string describe_accounts(const core::AccountSettings &accounts)
{
    std::string text = accounts.root_password_hash.empty() ? "" : "the root password";
    if (!accounts.users.empty())
    {
        text += (text.empty() ? "" : " and ") + std::to_string(accounts.users.size()) + " user(s)";
    }
    return text;
}

/// @brief Formats the current wall-clock time as an ISO-8601 UTC timestamp.
///
/// @return Timestamp in `YYYY-MM-DDTHH:MM:SSZ` form.
/// @throws std::runtime_error If UTC time conversion fails.
std::string current_utc_timestamp()
{
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc_time{};
    if (gmtime_r(&now, &utc_time) == nullptr)
        throw std::runtime_error("Unable to format the package installation timestamp.");
    std::ostringstream timestamp;
    timestamp << std::put_time(&utc_time, "%Y-%m-%dT%H:%M:%SZ");
    return timestamp.str();
}

/// @brief Converts a package book enum to its stable lowercase database identifier.
///
/// @param book Package source book.
/// @return Lowercase book identifier stored in the installed database.
/// @throws None.
std::string installed_book_name(core::BookSource book)
{
    switch (book)
    {
    case core::BookSource::LFS:
        return "lfs";
    case core::BookSource::MLFS:
        return "mlfs";
    case core::BookSource::BLFS:
        return "blfs";
    case core::BookSource::GLFS:
        return "glfs";
    case core::BookSource::SLFS:
        return "slfs";
    case core::BookSource::Custom:
        return "custom";
    }
    return "custom";
}

/// @brief Finds the kernel `.config` that names the firmware to stage.
///
/// @param configured_kernel Configured host `.config`, if any.
/// @param primary_archive Kernel source archive, if any.
/// @param sources_dir Host sources directory holding the extracted tree.
/// @return Configured file, else the extracted tree's `.config` when present.
/// @throws None.
std::optional<std::filesystem::path>
kernel_firmware_config_path(const std::optional<std::filesystem::path> &configured_kernel,
                            const core::SourceArtifact *primary_archive,
                            const std::filesystem::path &sources_dir)
{
    if (configured_kernel)
    {
        return configured_kernel;
    }
    if (primary_archive == nullptr)
    {
        return std::nullopt;
    }
    const std::filesystem::path candidate =
        sources_dir / detail::archive_stem(primary_archive->filename) / ".config";
    std::error_code candidate_error;
    if (std::filesystem::is_regular_file(candidate, candidate_error) && !candidate_error)
    {
        return candidate;
    }
    return std::nullopt;
}
} // namespace

namespace detail
{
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
                              bool preserve_timestamp)
{
    const auto existing = database.packages.find(node.node_id);
    const bool was_explicit =
        existing != database.packages.end() && existing->second.explicit_install;
    const bool explicitly_requested =
        std::any_of(explicit_install_packages.begin(), explicit_install_packages.end(),
                    [&](const std::string &requested)
                    {
                        // "blfs:xorg7-lib/libX11" requests a member of the group.
                        return requested == node.node_id ||
                               requested.starts_with(node.node_id + core::kGroupMemberSeparator);
                    });
    const bool is_base_package =
        node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS;

    InstalledPackageRecord record;
    record.node_id = node.node_id;
    record.name = node.name;
    record.version = infer_node_version(node);
    record.book = installed_book_name(node.book);
    record.node_hash = node_hash;
    record.dependencies = node.resolved_dependencies;
    record.runtime_dependencies = node.resolved_runtime_dependencies;
    record.dependencies_recorded = true;
    record.subpackages = node.selected_subpackages;
    record.explicit_install = was_explicit || (explicitly_requested && !is_base_package);
    record.installed_at = preserve_timestamp && existing != database.packages.end() &&
                                  !existing->second.installed_at.empty()
                              ? existing->second.installed_at
                              : current_utc_timestamp();

    database.schema_version = 1;
    database.distro_name = plan.distro_name;
    database.profile = plan.profile;
    database.target_arch = plan.target_arch;
    database.init_system = plan.init_system;
    database.packages.insert_or_assign(node.node_id, std::move(record));
    save_installed_database(rootfs, database);
}
} // namespace detail

Executor::PlanRun::PlanRun(Executor &executor, const core::BuildPlan &plan)
    : executor_(executor)
    , opts_(executor.opts_)
    , jail_(executor.jail_)
    , plan_(plan)
    , checkpoint_path_(executor.opts_.log_dir / "build-state.json")
{
    if (!plan_.system.kernel_config.empty())
    {
        configured_kernel_ =
            std::filesystem::absolute(plan_.system.kernel_config).lexically_normal();
        if (!std::filesystem::is_regular_file(*configured_kernel_))
        {
            throw std::runtime_error(
                "Configured kernel .config file does not exist or is not a regular file: " +
                configured_kernel_->string());
        }
    }
    if (!plan_.system.fstab_file.empty() &&
        !std::filesystem::is_regular_file(
            std::filesystem::absolute(plan_.system.fstab_file).lexically_normal()))
    {
        throw std::runtime_error("Configured fstab file does not exist or is not a regular file: " +
                                 plan_.system.fstab_file);
    }
    if (opts_.resume)
    {
        progress_ =
            load_build_checkpoint(checkpoint_path_, opts_.rootfs_dir, opts_.sources_dir, plan_);
    }
    if (opts_.skip_setup)
    {
        progress_.host_requirements_passed = true;
        progress_.bootstrap_completed = true;
        progress_.chroot_setup_completed = true;
    }
    if (!opts_.dry_run)
    {
        installed_database_ = load_installed_database(opts_.rootfs_dir);
        if (const std::size_t migrated = migrate_legacy_manifests(opts_.rootfs_dir, opts_.log_dir))
        {
            std::cout << "[MIGRATE] Moved " << migrated << " package manifests into "
                      << manifest_store_directory(opts_.rootfs_dir).string() << '\n';
        }
    }
    snapshot_scope_ = snapshot_scope_for(opts_.target_mode == TargetMode::Live);
    if (!opts_.dry_run && opts_.track_files && opts_.tracking_method != TrackingMethod::Snapshot)
    {
        std::ifstream mountinfo_stream("/proc/self/mountinfo");
        const std::string mountinfo((std::istreambuf_iterator<char>(mountinfo_stream)),
                                    std::istreambuf_iterator<char>());
        std::error_code canonical_error;
        const std::filesystem::path canonical_rootfs =
            std::filesystem::weakly_canonical(opts_.rootfs_dir, canonical_error);
        overlay_submounts_ = overlay_submount_points(
            canonical_error ? opts_.rootfs_dir : canonical_rootfs, opts_.sources_dir, mountinfo);
    }
    optimization_policy_.emplace(opts_);
    effective_test_level_ =
        opts_.test_level == "none" && opts_.run_tests ? "all" : opts_.test_level;
}

bool Executor::PlanRun::execute()
{
    if (!check_host_requirements() || !prepare_target())
    {
        return false;
    }
    const ProgressMode mode =
        choose_progress_mode(opts_.dry_run, opts_.verbose, ::isatty(STDOUT_FILENO) != 0);
    progress_display_.emplace(plan_, progress_.packages, mode);
    emit_build_started();
    std::optional<bool> stopped;
    try
    {
        if (!run_package_loop())
        {
            stopped = false;
        }
        else if (stopped_early_)
        {
            stopped = true;
        }
    }
    catch (...)
    {
        progress_display_.reset();
        throw;
    }
    progress_display_.reset();
    if (stopped)
    {
        return *stopped;
    }
    return apply_accounts(AccountPass::Final) && finish();
}

/// @brief Builds the plan's nodes in order until one fails or a stop is requested.
///
/// @details A stop request (`SIGINT`) is honoured before the next node; a stop after the
/// current package (`SIGUSR1`) and the `--break-at` node end the loop as a breakpoint.
/// @return False when a node failed or the run was interrupted; true otherwise (including
///         breakpoints, see `stopped_early_`).
/// @throws std::runtime_error If a filesystem operation fails.
bool Executor::PlanRun::run_package_loop()
{
    const std::vector<std::string> &order = plan_.execution_order;
    for (std::size_t index = 0; index < order.size(); ++index)
    {
        const std::string &node_id = order[index];
        if (build_stop_requested())
        {
            stop_run(node_id, "interrupted");
            return false;
        }
        if (progress_display_)
        {
            progress_display_->start_node(node_id);
        }
        node_result_ = nullptr;
        const NodeOutcome outcome = build_node(node_id);
        // The --break-at node was not built: it does not count as done.
        if (progress_display_ && outcome != NodeOutcome::Break)
        {
            progress_display_->finish_node();
        }
        emit_node_result();
        if (outcome == NodeOutcome::Failed)
        {
            if (build_stop_requested())
            {
                stop_run(node_id, "interrupted");
            }
            return false;
        }
        if (outcome == NodeOutcome::Break)
        {
            stopped_early_ = true;
            return true;
        }
        if (stop_after_package_requested() && index + 1 < order.size())
        {
            stop_run(order[index + 1], "stop-after-package");
            stopped_early_ = true;
            return true;
        }
    }
    return true;
}

/// @brief Saves the checkpoint, reports where the run stopped, and writes `build_stopped`.
/// @param next_node_id Node that did not run (the failed node after an interrupt).
/// @param reason `interrupted`, `stop-after-package`, or `break-at`.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::stop_run(const std::string &next_node_id, std::string_view reason)
{
    if (!opts_.dry_run)
    {
        save_progress();
    }
    if (reason == "interrupted")
    {
        std::cout << "[STOP]  Stopped by request at " << next_node_id
                  << "; continue with --resume\n";
    }
    else if (reason == "stop-after-package")
    {
        std::cout << "[BREAK] Stopping before " << next_node_id
                  << " as requested; continue with --resume\n";
    }
    EventStream &events = EventStream::process();
    if (events.is_open())
    {
        events.emit({{"event", "build_stopped"},
                     {"reason", std::string(reason)},
                     {"node_id", next_node_id},
                     {"log_dir", opts_.log_dir.string()}});
    }
}

/// @brief Saves the whole checkpoint.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::save_progress()
{
    save_build_progress(checkpoint_path_, opts_.rootfs_dir, opts_.sources_dir, plan_, progress_);
}

/// @brief Runs the plan's host requirements script unless it already passed.
/// @return False when the host does not meet the requirements.
/// @throws std::runtime_error If the script cannot be started.
bool Executor::PlanRun::check_host_requirements()
{
    if (opts_.skip_setup)
    {
        std::cout << "[SKIP] Initial setup for existing target system\n";
        return true;
    }
    if (progress_.host_requirements_passed)
    {
        std::cout << "[SKIP]  Host requirements check already passed\n";
        return true;
    }
    std::cout << "[CHECK] Running " << plan_.host_requirements_book
              << " host requirements script\n";
    const auto result = alfs::parser::HostRequirements::run_script(plan_.host_requirements_script);
    std::cout << result.output;
    if (!result.passed)
    {
        std::cerr << "[ERROR] Host requirements check failed; build cannot continue\n";
        return false;
    }
    progress_.host_requirements_passed = true;
    return true;
}

/// @brief Creates the build directories and runs the Chapter 4 directory setup.
/// @return False when a bootstrap command fails.
/// @throws std::runtime_error If a directory or the checkpoint cannot be written.
bool Executor::PlanRun::prepare_target()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup)
        {
            for (const std::string &command : plan_.bootstrap_layout_commands)
            {
                std::cout << "[DRY-RUN BOOTSTRAP] " << command << "\n";
            }
        }
        return true;
    }
    std::filesystem::create_directories(opts_.rootfs_dir);
    std::filesystem::create_directories(opts_.sources_dir);
    std::filesystem::create_directories(opts_.log_dir);
    std::filesystem::create_directories(opts_.log_dir / "packages");
    if (!opts_.cache_dir.empty())
    {
        std::filesystem::create_directories(opts_.cache_dir);
    }
    save_progress();
    if (progress_.bootstrap_completed)
    {
        return true;
    }

    if (chmod(opts_.sources_dir.c_str(), S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX) != 0)
    {
        throw std::runtime_error("Unable to set writable sticky permissions on " +
                                 opts_.sources_dir.string() + ": " + std::strerror(errno));
    }
    for (const std::string &command : plan_.bootstrap_layout_commands)
    {
        std::cout << "[BOOTSTRAP] " << command << "\n";
        const int rc = jail_.run_in_context(core::ExecContext::HostCrossUser, command, {},
                                            opts_.rootfs_dir, plan_.host_cross_env_script);
        if (rc != 0)
        {
            std::cerr << "[ERROR] Chapter 4 directory setup failed with exit code " << rc << "\n";
            return false;
        }
    }
    progress_.bootstrap_completed = true;
    save_progress();
    return true;
}

/// @brief Builds, skips, or lists one plan node.
/// @param node_id Plan node identifier.
/// @return Whether to continue, stop at the breakpoint, or fail the run.
/// @throws std::runtime_error If a filesystem operation fails.
Executor::PlanRun::NodeOutcome Executor::PlanRun::build_node(const std::string &node_id)
{
    if (!opts_.break_at.empty() && node_id == opts_.break_at)
    {
        std::cout << (opts_.dry_run ? "[DRY-RUN BREAK] Stopping before "
                                    : "[BREAK] Stopping before ")
                  << node_id << (opts_.dry_run ? "\n" : " as requested\n");
        stop_run(node_id, "break-at");
        return NodeOutcome::Break;
    }

    NodeRun run(node_id, plan_.nodes.at(node_id));
    const core::PackageNode &node = run.node;
    if (node.context != core::ExecContext::HostCrossUser && !prepare_chroot_stage())
    {
        return NodeOutcome::Failed;
    }
    if (detail::is_kernel_node(node))
    {
        prepare_system_configuration();
    }
    if (!users_pass_before(node))
    {
        return NodeOutcome::Failed;
    }

    evaluate_node(run);
    if (opts_.resume && run.unchanged_completed && !run.dependency_rebuilt && !run.force_reinstall)
    {
        std::cout << "[SKIP]  " << node.node_id << " already completed\n";
        if (progress_display_)
        {
            progress_display_->skip_node();
        }
        record_node_result(run, "package_skipped");
        if (!opts_.dry_run)
        {
            detail::record_installed_package(opts_.rootfs_dir, installed_database_, plan_,
                                             run.effective(), run.node_hash,
                                             opts_.explicit_install_packages, true);
        }
        return NodeOutcome::Continue;
    }

    rebuilt_nodes_.insert(node_id);
    std::cout << "[" << (run.has_saved_state ? "REBUILD" : "BUILD") << "] " << node.node_id << " ("
              << node.name << ")\n";
    start_node_state(run);
    if (!opts_.dry_run)
    {
        persist_node_state(run);
    }
    // Grouped pages (package:<member> units) unpack every member themselves
    // inside their loop (tar -xf $package / $file / $longpackage, ...), so no
    // single primary archive is extracted.
    if (!run.has_package_units)
    {
        run.primary_archive = detail::select_primary_archive(node, node.artifacts);
    }
    if (opts_.dry_run)
    {
        emit_package_started(run);
        print_dry_run_node(run);
        record_node_result(run, "package_finished");
        return NodeOutcome::Continue;
    }
    if (!prepare_sources(run))
    {
        return NodeOutcome::Failed;
    }
    const bool installed = install_node(run);
    record_node_result(run, installed ? "package_finished" : "package_failed");
    if (!installed && !run.source_tree_error.empty())
    {
        node_result_["phase"] = "sources";
        node_result_["error"] = run.source_tree_error;
    }
    return installed ? NodeOutcome::Continue : NodeOutcome::Failed;
}

/// @details A source that cannot be fetched or verified ends the node like a failed
/// command: the reason goes to the package log and to a `package_failed` event with
/// `"phase": "sources"`, and the checkpoint marks the node failed, so a retry or a
/// resume starts with this node.
bool Executor::PlanRun::prepare_sources(NodeRun &run)
{
    try
    {
        detail::prepare_node_artifacts(run.node, opts_);
        return true;
    }
    catch (const std::exception &error)
    {
        const std::string reason = error.what();
        run.package_log_path = package_log_path(opts_.log_dir, run.node_id);
        std::error_code directory_error;
        std::filesystem::create_directories(run.package_log_path.parent_path(), directory_error);
        std::ofstream package_log(run.package_log_path, std::ios::trunc);
        package_log << "[SOURCES] Failed preparing sources for " << run.node_id << ":\n"
                    << reason << '\n';
        if (!package_log)
        {
            throw std::runtime_error("Unable to write package log " +
                                     run.package_log_path.string() + ".");
        }
        std::cerr << "[ERROR] Failed preparing sources for " << run.node_id << ": " << reason
                  << '\n';
        run.state["status"] = "failed";
        persist_node_state(run);
        record_node_result(run, "package_failed");
        node_result_["phase"] = "sources";
        node_result_["error"] = reason;
        return false;
    }
}

/// @brief Runs the Chapter 7 chroot setup and the optional temporary-system snapshot once.
/// @return False when a chroot setup command fails.
/// @throws std::runtime_error If the checkpoint or snapshot cannot be written.
bool Executor::PlanRun::prepare_chroot_stage()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup && !dry_run_chroot_setup_logged_)
        {
            for (const std::string &command : plan_.chroot_setup_commands)
            {
                std::cout << "[DRY-RUN CHROOT-SETUP] " << command << "\n";
            }
            dry_run_chroot_setup_logged_ = true;
        }
    }
    else if (!progress_.chroot_setup_completed)
    {
        // The setup commands write to the terminal directly.
        const BuildProgress::Pause pause(progress_display_ ? &*progress_display_ : nullptr);
        for (const std::string &command : plan_.chroot_setup_commands)
        {
            const int rc = jail_.run_in_context(core::ExecContext::ChrootRoot, command, {},
                                                std::filesystem::path("/"));
            if (rc != 0)
            {
                std::cerr << "[ERROR] Chapter 7 chroot setup failed with exit code " << rc << "\n";
                return false;
            }
        }
        progress_.chroot_setup_completed = true;
        save_progress();
    }

    if (!opts_.save_temp_system || progress_.temp_system_saved)
    {
        return true;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SNAPSHOT] Saving temporary system archive to "
                  << opts_.temp_system_output << '\n';
        progress_.temp_system_saved = true;
        return true;
    }
    std::cout << "[SNAPSHOT] Saving temporary system archive to " << opts_.temp_system_output
              << "...\n";
    detail::export_rootfs(plan_, opts_.rootfs_dir, opts_.temp_system_output,
                          opts_.log_dir / "ownership-map.tsv");
    progress_.temp_system_saved = true;
    save_progress();
    return true;
}

/// @brief Writes the Chapter 9-10 system configuration before the kernel builds.
/// @throws std::runtime_error If a configuration file cannot be written.
void Executor::PlanRun::prepare_system_configuration()
{
    if (progress_.system_config_completed)
    {
        return;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SYSTEM-CONFIG] Prepare Chapter 9-10 files in " << opts_.rootfs_dir
                  << "\n";
        return;
    }
    detail::write_system_configuration(opts_.rootfs_dir, plan_);
    progress_.system_config_completed = true;
    save_progress();
}

/// @brief Creates or updates the configured accounts once their settings change.
///
/// @details The users pass runs before the first package after the base system (shadow
/// is installed by then), so book commands that name `<username>` find the user; the
/// final pass runs after the package loop and adds the sudo rules and the groups later
/// packages created. Each pass keeps its settings hash in the checkpoint: `--resume`
/// skips a pass while the settings are unchanged and applies it again otherwise.
/// @param pass Which pass to run.
/// @return False when the account script fails.
/// @throws std::runtime_error If the password file or the checkpoint cannot be written.
bool Executor::PlanRun::apply_accounts(AccountPass pass)
{
    const std::string hash = account_settings_hash(opts_.accounts);
    std::string &applied =
        pass == AccountPass::Users ? progress_.accounts_users_hash : progress_.accounts_hash;
    const std::string label = pass == AccountPass::Users ? "users" : "accounts";
    if (hash.empty() || hash == applied)
    {
        if (!hash.empty())
        {
            std::cout << "[SKIP]  The " << label << " pass was already applied\n";
        }
        return true;
    }
    const std::filesystem::path chroot_file = std::filesystem::path("/") / kAccountPasswordFile;
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN ACCOUNTS] Apply " << describe_accounts(opts_.accounts)
                  << (pass == AccountPass::Users ? " without sudo rules" : "")
                  << " in ChrootRoot; hashes go through " << chroot_file.string() << "\n";
        return true;
    }
    std::cout << "[ACCOUNTS] Applying " << describe_accounts(opts_.accounts)
              << (pass == AccountPass::Users ? " (sudo rules after the last package)" : "") << "\n";
    if (!run_account_script(account_setup_script(opts_.accounts, chroot_file.string(), pass)))
    {
        return false;
    }
    applied = hash;
    save_progress();
    return true;
}

/// @brief Runs the users pass once, before the first node after the base system.
/// @param node Node about to build.
/// @return False when the users pass failed.
/// @throws std::runtime_error If the password file or the checkpoint cannot be written.
bool Executor::PlanRun::users_pass_before(const core::PackageNode &node)
{
    if (users_pass_checked_ || node.book == core::BookSource::LFS ||
        node.book == core::BookSource::MLFS)
    {
        return true;
    }
    users_pass_checked_ = true;
    return apply_accounts(AccountPass::Users);
}

/// @brief Runs an account script in the chroot with the password file in place.
/// @param script Script from account_setup_script().
/// @return False when the script fails.
/// @throws std::runtime_error If the password file cannot be written or the sandbox fails.
bool Executor::PlanRun::run_account_script(const std::string &script)
{
    const std::filesystem::path host_file = opts_.rootfs_dir / kAccountPasswordFile;
    const std::filesystem::path log_file = opts_.log_dir / "accounts.log";
    const std::string lines = account_password_lines(opts_.accounts);
    int rc = -1;
    try
    {
        // Inside the try: whatever fails, the file with the hashes is removed.
        if (!lines.empty())
        {
            write_account_password_file(host_file, lines);
        }
        // Verbose: the script's output goes to the terminal directly.
        const BuildProgress::Pause pause(progress_display_ ? &*progress_display_ : nullptr);
        rc = jail_.run_in_context(core::ExecContext::ChrootRoot, script, {},
                                  std::filesystem::path("/"), "", log_file, true);
    }
    catch (...)
    {
        std::error_code ignored;
        std::filesystem::remove(host_file, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(host_file, ignored);
    if (rc != 0)
    {
        std::cerr << "[ERROR] Account setup failed with exit code " << rc << "; see "
                  << log_file.string() << "\n";
        return false;
    }
    return true;
}

/// @brief Computes the node's effective form, hash, and resume decision inputs.
/// @param run Node state to fill.
/// @throws None.
void Executor::PlanRun::evaluate_node(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    run.optimized = optimization_policy_->apply(node);
    run.run_tests = should_run_tests_for_node(run.effective(), effective_test_level_);
    run.kernel_node = detail::is_kernel_node(node);

    const auto saved_node = progress_.packages.find(run.node_id);
    run.has_saved_state = saved_node != progress_.packages.end();
    run.previous_state = run.has_saved_state ? saved_node.value() : nlohmann::json::object();
    run.dependency_rebuilt =
        opts_.cascade_rebuild &&
        std::any_of(node.resolved_dependencies.begin(), node.resolved_dependencies.end(),
                    [&](const std::string &dependency)
                    { return rebuilt_nodes_.contains(dependency); });
    run.tests_newly_enabled =
        run.has_saved_state && !run.previous_state.value("run_tests", false) && run.run_tests;
    run.force_reinstall =
        std::find(opts_.reinstall_packages.begin(), opts_.reinstall_packages.end(), run.node_id) !=
        opts_.reinstall_packages.end();
    run.env_preamble = node.env_preamble.empty() ? plan_.host_cross_env_script : node.env_preamble;
    run.inherited_env =
        node.context == core::ExecContext::HostCrossUser ? run.env_preamble : std::string{};
    run.node_hash = run.effective().compute_node_hash(run.inherited_env);
    run.unchanged_completed =
        run.has_saved_state && run.previous_state.value("status", std::string{}) == "completed" &&
        run.previous_state.value("node_hash", std::string{}) == run.node_hash &&
        run.previous_state.value("run_tests", false) == run.run_tests;

    run.has_package_units =
        std::any_of(node.steps.begin(), node.steps.end(), [](const core::BuildStep &step)
                    { return step.resume_unit.starts_with("package:"); });
    run.has_resume_units =
        std::any_of(node.steps.begin(), node.steps.end(),
                    [](const core::BuildStep &step) { return !step.resume_unit.empty(); });
}

/// @brief Starts the node's checkpoint entry and finds the first step to run.
///
/// @details With resume units, the first step is the first unit that is not
/// recorded as completed with its current hash; a dependency rebuild, newly
/// enabled tests, or a forced reinstall restart from the first unit.
///
/// @param run Node state to update.
/// @throws None.
void Executor::PlanRun::start_node_state(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    run.state = run.previous_state;
    if (!run.state.is_object())
    {
        run.state = nlohmann::json::object();
    }
    if (!run.state.contains("units") || !run.state["units"].is_object())
    {
        run.state["units"] = nlohmann::json::object();
    }
    if (!run.state.contains("subpackages") || !run.state["subpackages"].is_object())
    {
        run.state["subpackages"] = nlohmann::json::object();
    }
    run.state["status"] = "building";
    run.state["node_hash"] = run.node_hash;
    run.state["run_tests"] = run.run_tests;

    run.first_invalid_step = node.steps.size();
    if (!run.has_resume_units)
    {
        return;
    }
    const auto &saved_units = run.state["units"];
    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const auto &step = node.steps[step_index];
        if (step.resume_unit.empty())
        {
            continue;
        }
        const std::string step_hash = run.effective().compute_step_hash(step, run.inherited_env);
        // A hand-edited or damaged checkpoint (a unit that is not an object, a
        // status that is not a string) only makes the unit run again.
        const auto saved = saved_units.find(step.resume_unit);
        const auto text_of = [&](const char *key)
        {
            const auto field = saved->find(key);
            return field != saved->end() && field->is_string() ? field->get<std::string>()
                                                               : std::string{};
        };
        const bool unit_is_complete = saved != saved_units.end() && saved->is_object() &&
                                      text_of("status") == "completed" &&
                                      text_of("node_hash") == step_hash;
        if (!unit_is_complete)
        {
            run.first_invalid_step = step_index;
            break;
        }
    }
    if (run.dependency_rebuilt || run.tests_newly_enabled || run.force_reinstall)
    {
        run.first_invalid_step = 0;
    }
}

/// @brief Prints the commands a node would run, without running them.
/// @param run Evaluated node state.
/// @throws std::runtime_error If a grouped download or firmware list is invalid.
void Executor::PlanRun::print_dry_run_node(const NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    if (run.primary_archive)
    {
        std::cout << "[DRY-RUN EXTRACT] tar -xf "
                  << (opts_.sources_dir / run.primary_archive->filename).string() << " -C "
                  << opts_.sources_dir.string() << "\n";
    }
    bool kernel_config_logged = false;
    const std::string source_tree =
        run.primary_archive
            ? (opts_.sources_dir / detail::archive_stem(run.primary_archive->filename)).string()
            : std::string("extracted kernel tree");
    const auto log_kernel_configuration = [&]
    {
        if (!run.kernel_node || kernel_config_logged)
        {
            return;
        }
        if (configured_kernel_)
        {
            std::cout << "[DRY-RUN KERNEL-CONFIG] Copy " << configured_kernel_->string() << " to "
                      << (std::filesystem::path(source_tree) / ".config").string()
                      << " and run make olddefconfig\n";
        }
        else
        {
            std::cout << "[DRY-RUN KERNEL-CONFIG] Run make defconfig in " << source_tree << "\n";
        }
        kernel_config_logged = true;
    };
    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const auto &step = node.steps[step_index];
        if (run.has_resume_units && !step.resume_unit.empty() &&
            step_index < run.first_invalid_step)
        {
            std::cout << "  [SKIP] " << step.resume_unit << " already completed\n";
            continue;
        }
        for (const auto &command : step.commands)
        {
            const std::string display_command = detail::effective_command(step, node, command);
            const bool kernel_make = run.kernel_node && detail::is_make_command(display_command);
            const bool mrproper = display_command.find("mrproper") != std::string::npos;
            if (kernel_make && !mrproper)
            {
                log_kernel_configuration();
            }
            std::cout << "  $ " << display_command << "\n";
            if (kernel_make && mrproper)
            {
                log_kernel_configuration();
            }
        }
    }
    if (keeps_build_tree(run))
    {
        std::cout << "[DRY-RUN KEEP-TREE] Move " << source_tree << " to /usr/src/"
                  << detail::archive_stem(run.primary_archive->filename) << "\n";
    }
    if (run.kernel_node)
    {
        stage_kernel_firmware(run, true);
    }
}

/// @brief Stages the firmware files the kernel configuration builds in.
/// @param run Kernel node state.
/// @param dry_run Whether to only print what would be staged.
/// @throws std::runtime_error If the firmware cannot be found or copied.
void Executor::PlanRun::stage_kernel_firmware(const NodeRun &run, bool dry_run) const
{
    const auto config_path =
        kernel_firmware_config_path(configured_kernel_, run.primary_archive, opts_.sources_dir);
    if (!config_path)
    {
        return;
    }
    const ExtraFirmwareConfig firmware_config = parse_extra_firmware_config(*config_path);
    FirmwareStagingOptions firmware_options;
    firmware_options.rootfs_dir = opts_.rootfs_dir;
    firmware_options.source_cache_dir = opts_.source_cache_dir;
    firmware_options.dry_run = dry_run;
    firmware_options.downloader =
        [this](const std::string &url, const std::filesystem::path &part_path)
    {
        HttpDownloadOptions download;
        download.connect_timeout_seconds = opts_.download_timeout;
        download.retries = opts_.download_retries;
        download.should_stop = [] { return build_stop_requested(); };
        return http_download(url, part_path, download).ok;
    };
    ensure_kernel_firmware(firmware_config, firmware_options);
}

/// @brief Stores the node's checkpoint entry and saves the checkpoint.
/// @param run Node state.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::persist_node_state(const NodeRun &run)
{
    progress_.packages[run.node_id] = run.state;
    save_progress();
}

/// @brief Strips debug symbols when requested and exports the final rootfs archive.
/// @return False when stripping fails.
/// @throws std::runtime_error If the archive cannot be written.
bool Executor::PlanRun::finish()
{
    if (opts_.strip_binaries)
    {
        if (opts_.dry_run)
        {
            std::cout << "[DRY-RUN STRIP] Stripping debug symbols in ChrootRoot\n";
        }
        else
        {
            std::cout << "[STRIP] Stripping debug symbols from libraries and binaries...\n";
            const std::filesystem::path stripped_list =
                opts_.rootfs_dir / std::filesystem::path(kStrippedFilesList).relative_path();
            std::filesystem::create_directories(stripped_list.parent_path());
            {
                std::ofstream reset(stripped_list, std::ios::trunc);
                if (!reset)
                    throw std::runtime_error("Unable to create " + stripped_list.string());
            }
            const int strip_result = jail_.run_in_context(core::ExecContext::ChrootRoot,
                                                          make_debug_symbol_strip_script(), {},
                                                          std::filesystem::path("/"));
            // Stripping changes file contents after their manifests were
            // written; refresh the digests even after a partial run so
            // uninstall still recognizes the files as the package's own.
            const std::size_t refreshed = refresh_manifest_file_digests(
                opts_.rootfs_dir, opts_.log_dir, take_stripped_files(stripped_list));
            if (refreshed > 0)
                std::cout << "[STRIP] Updated " << refreshed << " manifest entr"
                          << (refreshed == 1 ? "y" : "ies") << " for stripped files.\n";
            if (strip_result != 0)
            {
                std::cerr << "[ERROR] Debug-symbol stripping failed with exit code " << strip_result
                          << "\n";
                return false;
            }
        }
    }
    if (!opts_.dry_run && !opts_.no_export)
    {
        detail::export_rootfs(plan_, opts_.rootfs_dir, opts_.output_file,
                              opts_.log_dir / "ownership-map.tsv");
    }
    return true;
}

} // namespace alfs::runner
