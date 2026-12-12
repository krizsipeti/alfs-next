#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Optimization.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace alfs::runner
{
    namespace
    {
        /// @brief Returns the saved state for a node, or an empty JSON object.
        ///
        /// @param packages Package-state map from the checkpoint.
        /// @param node_id Plan node identifier to locate.
        /// @return The existing node state or an empty object when absent.
        /// @throws None.
        nlohmann::json saved_node_state(
            const nlohmann::json &packages,
            const std::string &node_id)
        {
            const auto saved_node = packages.find(node_id);
            return saved_node == packages.end()
                       ? nlohmann::json::object()
                       : saved_node.value();
        }

        /// @brief Formats a megabyte estimate using MB or GB display units.
        ///
        /// @param estimate_mb Disk-space estimate in megabytes.
        /// @return One-decimal MB or two-decimal GB representation.
        /// @throws None.
        std::string format_disk_estimate(double estimate_mb)
        {
            std::ostringstream output;
            if (estimate_mb >= 1024.0)
            {
                output << std::fixed << std::setprecision(2)
                       << estimate_mb / 1024.0 << " GB";
            }
            else
            {
                output << std::fixed << std::setprecision(1)
                       << estimate_mb << " MB";
            }
            return output.str();
        }

        /// @brief Tests whether a node checkpoint represents an unchanged completed build.
        ///
        /// @param state Saved state for the node.
        /// @param node_hash Current content hash for the node.
        /// @param run_tests Current package test setting.
        /// @return True when status, hash, and test setting all match.
        /// @throws nlohmann::json::type_error If a checkpoint field has an invalid type.
        bool is_unchanged_completed(
            const nlohmann::json &state,
            const std::string &node_hash,
            bool run_tests)
        {
            return state.value("status", std::string{}) == "completed" &&
                   state.value("node_hash", std::string{}) == node_hash &&
                   state.value("run_tests", false) == run_tests;
        }

        /// @brief Counts the valid completed prefix of a node's resume units.
        ///
        /// @param node Package node defining ordered resume units and their hashes.
        /// @param saved_state Previously checkpointed package state.
        /// @param inherited_env Environment preamble included in step hashes.
        /// @return Number of completed units before the first invalid checkpoint.
        /// @throws std::runtime_error If computing a step hash fails.
        std::size_t completed_unit_prefix(
            const core::PackageNode &node,
            const nlohmann::json &saved_state,
            const std::string &inherited_env)
        {
            const auto units = saved_state.find("units");
            std::size_t completed = 0;
            for (const core::BuildStep &step : node.steps)
            {
                if (step.resume_unit.empty())
                {
                    continue;
                }
                if (units == saved_state.end() || !units->is_object() ||
                    !units->contains(step.resume_unit))
                {
                    break;
                }

                const auto &unit_state = units->at(step.resume_unit);
                if (unit_state.value("status", std::string{}) != "completed" ||
                    unit_state.value("node_hash", std::string{}) !=
                        node.compute_step_hash(step, inherited_env))
                {
                    break;
                }
                ++completed;
            }
            return completed;
        }

        /// @brief Maps a node action to its terminal table label.
        ///
        /// @param action Action selected for a plan node.
        /// @return Short label displayed in the status table.
        /// @throws None.
        std::string action_label(BuildNodeAction action)
        {
            switch (action)
            {
            case BuildNodeAction::Skip:
                return "SKIP";
            case BuildNodeAction::Build:
                return "BUILD";
            case BuildNodeAction::Rebuild:
                return "REBUILD";
            }
            return "BUILD";
        }

        /// @brief Joins the reasons for a node action into one terminal cell.
        ///
        /// @param reasons Ordered explanation strings.
        /// @return Comma-separated explanations, or an empty string.
        /// @throws None.
        std::string join_reasons(const std::vector<std::string> &reasons)
        {
            std::ostringstream output;
            for (std::size_t index = 0; index < reasons.size(); ++index)
            {
                if (index != 0)
                {
                    output << ", ";
                }
                output << reasons[index];
            }
            return output.str();
        }
    } // namespace

    /// @brief Selects test commands according to the package's book and XML identifier.
    ///
    /// @param node Package whose test steps may be executed.
    /// @param test_level Test selection: none, critical, or all.
    /// @return True when the node's test commands should run.
    /// @throws std::runtime_error If test_level is not none, critical, or all.
    bool should_run_tests_for_node(
        const core::PackageNode &node,
        std::string_view test_level)
    {
        if (test_level == "none")
        {
            return false;
        }
        if (test_level == "all")
        {
            return true;
        }
        if (test_level != "critical")
        {
            throw std::runtime_error(
                "Invalid test level '" + std::string(test_level) +
                "': expected none, critical, or all");
        }

        if (node.book != core::BookSource::LFS &&
            node.book != core::BookSource::MLFS)
        {
            return false;
        }

        const std::string_view xml_id(node.xml_id);
        if (xml_id.find("-pass1") != std::string_view::npos ||
            xml_id.find("-pass2") != std::string_view::npos)
        {
            return false;
        }

        constexpr std::array<std::string_view, 6> critical_packages = {
            "glibc", "binutils", "gcc", "gmp", "mpfr", "mpc"};
        return std::any_of(
            critical_packages.begin(), critical_packages.end(),
            [xml_id](std::string_view package)
            {
                return xml_id == package || xml_id.ends_with(package);
            });
    }

    /// @brief Normalizes build paths using the executor's rootfs and sources rules.
    ///
    /// @param opts Build options whose paths may be relative or use default sources.
    /// @return Copy of the options with absolute, normalized paths.
    /// @throws std::filesystem::filesystem_error If path normalization fails.
    BuildOptions normalize_build_options(BuildOptions opts)
    {
        opts.rootfs_dir = std::filesystem::absolute(opts.rootfs_dir).lexically_normal();
        if (opts.sources_dir == std::filesystem::path("/mnt/lfs/sources") &&
            opts.target_mode == TargetMode::Live)
        {
            // Keep build trees out of the live system's own /sources (it may
            // hold the user's LFS sources); the sandbox binds this to /sources.
            opts.sources_dir = opts.rootfs_dir / "var" / "tmp" / "alfs-sources";
        }
        else if (opts.sources_dir == std::filesystem::path("/mnt/lfs/sources") &&
                 opts.rootfs_dir != std::filesystem::path("/mnt/lfs"))
        {
            opts.sources_dir = opts.rootfs_dir / "sources";
        }
        opts.sources_dir = std::filesystem::absolute(opts.sources_dir).lexically_normal();
        opts.output_file = std::filesystem::absolute(opts.output_file).lexically_normal();
        opts.log_dir = std::filesystem::absolute(opts.log_dir).lexically_normal();
        opts.opt_blacklist_path =
            std::filesystem::absolute(opts.opt_blacklist_path).lexically_normal();
        opts.temp_system_output =
            std::filesystem::absolute(opts.temp_system_output).lexically_normal();
        if (!opts.cache_dir.empty())
        {
            opts.cache_dir = std::filesystem::absolute(opts.cache_dir).lexically_normal();
        }
        if (!opts.source_cache_dir.empty())
        {
            opts.source_cache_dir =
                std::filesystem::absolute(opts.source_cache_dir).lexically_normal();
        }
        return opts;
    }

    /// @brief Loads and validates an optional schema-v7 checkpoint for an environment.
    ///
    /// @param checkpoint_path Path to logs/build-state.json.
    /// @param rootfs Target root filesystem used by the build.
    /// @param sources Directory containing source files.
    /// @param plan Global profile, architecture, and init-system settings.
    /// @return Validated checkpoint data, or default empty state when no file exists.
    /// @throws std::runtime_error If the checkpoint is unreadable, invalid, or mismatched.
    BuildCheckpoint load_build_checkpoint(
        const std::filesystem::path &checkpoint_path,
        const std::filesystem::path &rootfs,
        const std::filesystem::path &sources,
        const core::BuildPlan &plan)
    {
        BuildCheckpoint progress;
        if (!std::filesystem::exists(checkpoint_path))
        {
            return progress;
        }

        std::ifstream input(checkpoint_path);
        if (!input)
        {
            throw std::runtime_error("Cannot read build checkpoint: " + checkpoint_path.string());
        }

        nlohmann::json checkpoint;
        input >> checkpoint;
        if (checkpoint.at("version").get<int>() != 7)
        {
            throw std::runtime_error("Unsupported build checkpoint version in " + checkpoint_path.string());
        }
        if (checkpoint.at("rootfs").get<std::string>() != rootfs.string())
        {
            throw std::runtime_error("Build checkpoint belongs to a different root filesystem.");
        }
        if (checkpoint.at("sources").get<std::string>() != sources.string())
        {
            throw std::runtime_error("Build checkpoint belongs to a different sources directory.");
        }
        if (checkpoint.at("profile").get<std::string>() != plan.profile ||
            checkpoint.at("target_arch").get<std::string>() != plan.target_arch ||
            checkpoint.at("init_system").get<std::string>() != plan.init_system)
        {
            throw std::runtime_error("Build checkpoint belongs to a different build environment.");
        }
        if (!checkpoint.at("packages").is_object())
        {
            throw std::runtime_error("Build checkpoint package state must be a JSON object.");
        }

        progress.exists = true;
        progress.host_requirements_passed =
            checkpoint.at("host_requirements_passed").get<bool>();
        progress.bootstrap_completed = checkpoint.at("bootstrap_completed").get<bool>();
        progress.chroot_setup_completed =
            checkpoint.at("chroot_setup_completed").get<bool>();
        progress.system_config_completed =
            checkpoint.at("system_config_completed").get<bool>();
        progress.temp_system_saved = checkpoint.value("temp_system_saved", false);
        progress.packages = checkpoint.at("packages");
        return progress;
    }

    /// @brief Inspects checkpoint state and predicts each node's resume action.
    ///
    /// @param plan Build plan to inspect in execution order.
    /// @param opts Rootfs, sources, logs, test, and cascade options for the preview.
    /// @return Structured build progress and resume-action report.
    /// @throws std::runtime_error If a checkpoint is invalid or belongs to another environment.
    BuildStatusReport inspect_build_status(
        const core::BuildPlan &plan,
        const BuildOptions &opts)
    {
        const BuildOptions normalized = normalize_build_options(opts);
        const BuildCheckpoint checkpoint = load_build_checkpoint(
            normalized.log_dir / "build-state.json",
            normalized.rootfs_dir,
            normalized.sources_dir,
            plan);
        const OptimizationPolicy optimization_policy(normalized);
        const std::string effective_test_level =
            normalized.test_level == "none" && normalized.run_tests
                ? "all"
                : normalized.test_level;

        BuildStatusReport report;
        report.distro_name = plan.distro_name;
        report.profile = plan.profile;
        report.target_arch = plan.target_arch;
        report.init_system = plan.init_system;
        report.checkpoint_exists = checkpoint.exists;
        report.host_requirements_passed = checkpoint.host_requirements_passed;
        report.bootstrap_completed = checkpoint.bootstrap_completed;
        report.chroot_setup_completed = checkpoint.chroot_setup_completed;
        report.system_config_completed = checkpoint.system_config_completed;
        report.total = plan.execution_order.size();
        report.total_estimated_sbu = plan.total_estimated_sbu();
        report.total_estimated_disk_mb = plan.total_estimated_disk_mb();

        std::vector<std::string> rebuilt_nodes;
        for (const std::string &node_id : plan.execution_order)
        {
            const core::PackageNode &node = plan.nodes.at(node_id);
            const std::optional<core::PackageNode> optimized_node =
                optimization_policy.apply(node);
            const core::PackageNode &effective_node =
                optimized_node ? *optimized_node : node;
            const bool run_tests_for_node = should_run_tests_for_node(
                effective_node, effective_test_level);
            const nlohmann::json previous_state =
                saved_node_state(checkpoint.packages, node_id);
            const bool has_saved_node = checkpoint.packages.contains(node_id);
            const std::string effective_env_preamble =
                node.env_preamble.empty() ? plan.host_cross_env_script : node.env_preamble;
            const std::string inherited_env =
                node.context == core::ExecContext::HostCrossUser
                    ? effective_env_preamble
                    : std::string{};
            const std::string node_hash =
                effective_node.compute_node_hash(inherited_env);
            const bool dependency_rebuilt = normalized.cascade_rebuild &&
                std::any_of(
                    node.resolved_dependencies.begin(), node.resolved_dependencies.end(),
                    [&](const std::string &dependency)
                    {
                        return std::find(rebuilt_nodes.begin(), rebuilt_nodes.end(), dependency) !=
                               rebuilt_nodes.end();
                    });
            const bool run_tests_enabled = has_saved_node &&
                !previous_state.value("run_tests", false) && run_tests_for_node;
            const bool unchanged_completed = has_saved_node &&
                is_unchanged_completed(previous_state, node_hash, run_tests_for_node);

            BuildNodeStatus node_status;
            node_status.node_id = node_id;
            node_status.name = node.name;
            for (const core::BuildStep &step : node.steps)
            {
                if (!step.resume_unit.empty())
                {
                    node_status.has_resume_units = true;
                }
            }
            if (node_status.has_resume_units)
            {
                node_status.total_units = static_cast<std::size_t>(std::count_if(
                    node.steps.begin(), node.steps.end(),
                    [](const core::BuildStep &step)
                    {
                        return !step.resume_unit.empty();
                    }));
            }

            if (unchanged_completed && !dependency_rebuilt)
            {
                node_status.action = BuildNodeAction::Skip;
                node_status.completed_units = node_status.total_units;
                ++report.skip_count;
            }
            else if (!has_saved_node)
            {
                node_status.action = BuildNodeAction::Build;
                ++report.build_count;
                rebuilt_nodes.push_back(node_id);
            }
            else
            {
                node_status.action = BuildNodeAction::Rebuild;
                if (previous_state.value("node_hash", std::string{}) != node_hash)
                {
                    node_status.reasons.emplace_back("build inputs changed");
                }
                if (run_tests_enabled)
                {
                    node_status.reasons.emplace_back("tests enabled");
                }
                else if (previous_state.value("run_tests", false) != run_tests_for_node)
                {
                    node_status.reasons.emplace_back("test setting changed");
                }
                if (previous_state.value("status", std::string{}) != "completed")
                {
                    node_status.reasons.emplace_back("previous build incomplete/failed");
                }
                if (dependency_rebuilt)
                {
                    for (const std::string &dependency : node.resolved_dependencies)
                    {
                        if (std::find(rebuilt_nodes.begin(), rebuilt_nodes.end(), dependency) !=
                            rebuilt_nodes.end())
                        {
                            node_status.reasons.emplace_back(
                                "dependency " + dependency + " changed");
                        }
                    }
                }
                ++report.rebuild_count;
                rebuilt_nodes.push_back(node_id);
            }

            if (node_status.has_resume_units &&
                node_status.action != BuildNodeAction::Skip)
            {
                node_status.completed_units = completed_unit_prefix(
                    effective_node, previous_state, inherited_env);
                if (dependency_rebuilt || run_tests_enabled)
                {
                    node_status.completed_units = 0;
                }
            }

            if (node_status.action != BuildNodeAction::Skip)
            {
                report.remaining_estimated_sbu += node.estimated_sbu;
                report.remaining_estimated_disk_mb += node.estimated_disk_mb;
            }
            if (report.next_node_id.empty() &&
                node_status.action != BuildNodeAction::Skip)
            {
                report.next_node_id = node_id;
            }
            report.nodes.push_back(std::move(node_status));
        }
        return report;
    }

    /// @brief Formats a build-status report for terminal output.
    ///
    /// @param report Status report produced by inspect_build_status.
    /// @param verbose Whether to include every skipped node.
    /// @return Human-readable status, estimate summaries, and node table.
    /// @throws std::runtime_error If formatting fails.
    std::string format_build_status(const BuildStatusReport &report, bool verbose)
    {
        std::ostringstream output;
        output << "Build status: " << report.distro_name << "\n"
               << "Profile: " << report.profile
               << " | Target architecture: " << report.target_arch
               << " | Init system: " << report.init_system << "\n"
               << "Checkpoint: " << (report.checkpoint_exists ? "present" : "not found") << "\n"
               << "Setup phases:\n";
        const auto phase = [&output](const char *name, bool complete)
        {
            output << "  [" << (complete ? "DONE" : "PENDING") << "] " << name << "\n";
        };
        phase("Host requirements", report.host_requirements_passed);
        phase("Bootstrap layout", report.bootstrap_completed);
        phase("Chroot setup", report.chroot_setup_completed);
        phase("System configuration", report.system_config_completed);
        output << "Summary: Skip " << report.skip_count
               << " | Build " << report.build_count
               << " | Rebuild " << report.rebuild_count
               << " | Total " << report.total << "\n";
        output << std::fixed << std::setprecision(1)
               << "Estimated SBU: " << report.total_estimated_sbu
               << " total | " << report.remaining_estimated_sbu
               << " remaining\n";
        output << "Estimated disk: "
               << format_disk_estimate(report.total_estimated_disk_mb)
               << " total | "
               << format_disk_estimate(report.remaining_estimated_disk_mb)
               << " remaining\n";
        output << "Next node: "
               << (report.next_node_id.empty() ? "none (all nodes are up to date)"
                                               : report.next_node_id)
               << "\n";
        output << "Packages:\n";

        bool omitted_skips = false;
        for (const BuildNodeStatus &node : report.nodes)
        {
            if (!verbose && node.action == BuildNodeAction::Skip)
            {
                omitted_skips = true;
                continue;
            }
            output << "  [" << action_label(node.action) << "] " << node.node_id;
            if (!node.name.empty() && node.name != node.node_id)
            {
                output << " (" << node.name << ")";
            }
            if (!node.reasons.empty())
            {
                output << " - " << join_reasons(node.reasons);
            }
            if (node.has_resume_units)
            {
                output << " [" << node.completed_units << "/" << node.total_units
                       << " units]";
            }
            output << "\n";
        }
        if (!verbose && omitted_skips)
        {
            output << "  " << report.skip_count
                   << " skipped node(s) omitted; use --verbose to list them.\n";
        }
        return output.str();
    }
} // namespace alfs::runner
