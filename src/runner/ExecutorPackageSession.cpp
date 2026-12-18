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

} // namespace

/// @brief Sets the parallel job count of a package for make, ninja, CMake, and Cargo.
///
/// @details `MAKEFLAGS` always gets the count. `NINJAJOBS` (read by the ninja LFS
/// builds), `CMAKE_BUILD_PARALLEL_LEVEL`, and `CARGO_BUILD_JOBS` get it unless
/// the node sets them itself, so ninja and Cargo no longer start a job per
/// processor behind `jobs`. Chroot steps also get `TESTSUITEFLAGS`, as the
/// books set it on entering the chroot. With `adaptive_jobs` the choice and its reason go to
/// the console and the package log.
///
/// @param run Node state; receives the variables in its environment.
/// @throws None.
void Executor::PlanRun::set_job_environment(NodeRun &run) const
{
    std::string note;
    const int jobs = package_job_count(opts_, core::json_int64(run.previous_state, "peak_rss_kb"),
                                       run.node.estimated_disk_mb, run.ram_tree_kb, note);
    const std::string count = std::to_string(jobs);
    run.env["MAKEFLAGS"] = "-j" + count;
    for (const char *name : {"NINJAJOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "CARGO_BUILD_JOBS"})
        run.env.try_emplace(name, count);
    // The books enter the chroot with TESTSUITEFLAGS="-j$(nproc)" (section 7.4)
    // for the autotest suites, which ignore MAKEFLAGS; the lfs user's
    // environment of section 4.4 has no such variable.
    if (run.node.context != core::ExecContext::HostCrossUser)
        run.env.try_emplace("TESTSUITEFLAGS", "-j" + count);
    if (note.empty())
        return;
    std::cout << "[JOBS] " << run.node_id << ": " << note << "\n" << std::flush;
    if (!run.package_log_path.empty())
    {
        std::ofstream log(run.package_log_path, std::ios::app);
        log << "alfs-next: parallel jobs " << note << '\n';
    }
}

/// @brief With `test_level = "none"`, switches off building the package's own test suite.
/// @details The meson test options come from the extracted tree's options
/// file; configuring `cmake` calls get `-DBUILD_TESTING=OFF`. The package log
/// names the meson options it turned off.
/// @param run Node state; receives the switches.
/// @throws std::bad_alloc If the switches cannot be stored.
void Executor::PlanRun::set_test_switches(NodeRun &run) const
{
    run.test_switches = {};
    if (effective_test_level_ != "none")
        return;
    run.test_switches.off = true;
    if (run.extracted_source_dir)
        run.test_switches.meson_flags = detail::meson_test_switches(*run.extracted_source_dir);
    if (run.test_switches.meson_flags.empty() || run.package_log_path.empty())
        return;
    std::ofstream log(run.package_log_path, std::ios::app);
    log << "alfs-next: test suite not built (test_level = none):";
    for (const std::string &flag : run.test_switches.meson_flags)
        log << ' ' << flag;
    log << '\n';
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
    set_test_switches(run);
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
/// or the staged `.config` plus `make olddefconfig`, then the kernel options
/// of the planned packages from `kernel_settings`) once: after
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
        const std::string package_options = core::kernel_options_script(node.kernel_settings);
        if (!package_options.empty())
        {
            detail::append_script(script, package_options);
        }
    };

    std::string script;
    for (const std::string &original_command : step.commands)
    {
        const std::string command =
            detail::effective_command(step, node, original_command, run.test_switches);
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

} // namespace alfs::runner
