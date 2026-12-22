#include "alfs/runner/BuildStatus.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/Optimization.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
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
nlohmann::json saved_node_state(const nlohmann::json &packages, const std::string &node_id)
{
    const auto saved_node = packages.find(node_id);
    return saved_node == packages.end() ? nlohmann::json::object() : saved_node.value();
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
        output << std::fixed << std::setprecision(2) << estimate_mb / 1024.0 << " GB";
    }
    else
    {
        output << std::fixed << std::setprecision(1) << estimate_mb << " MB";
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
bool is_unchanged_completed(const nlohmann::json &state, const std::string &node_hash,
                            bool run_tests)
{
    return core::json_string(state, "status") == "completed" &&
           core::json_string(state, "node_hash") == node_hash &&
           core::json_bool(state, "run_tests") == run_tests;
}

/// @brief Counts the valid completed prefix of a node's resume units.
///
/// @param node Package node defining ordered resume units and their hashes.
/// @param saved_state Previously checkpointed package state.
/// @param inherited_env Environment preamble included in step hashes.
/// @return Number of completed units before the first invalid checkpoint.
/// @throws std::runtime_error If computing a step hash fails.
std::size_t completed_unit_prefix(const core::PackageNode &node, const nlohmann::json &saved_state,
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
        if (units == saved_state.end() || !units->is_object() || !units->contains(step.resume_unit))
        {
            break;
        }

        const auto &unit_state = units->at(step.resume_unit);
        if (core::json_string(unit_state, "status") != "completed" ||
            core::json_string(unit_state, "node_hash") !=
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

/// @brief Resolves the symbolic links of a host path, as far as it exists.
///
/// @param path Absolute, normalized path.
/// @return @p path with the links of its existing components resolved
///     (std::filesystem::weakly_canonical()), or @p path itself when that fails.
/// @throws std::bad_alloc If memory runs out.
std::filesystem::path resolve_host_links(const std::filesystem::path &path)
{
    std::error_code error;
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(path, error);
    return error ? path : core::normal_path(resolved);
}

/// @brief Resolves the links of a build path, except for its part inside the rootfs.
///
/// @details Build steps can replace a directory inside the rootfs by a link,
/// and following it would lead host-side work out of the target (libarchive
/// refuses to extract through it, as it should). So the shortest leading
/// part of @p path that names the rootfs, however it is spelled, is replaced
/// by @p resolved_rootfs and the rest stays as written. Any other path, and
/// every path of a live build, whose rootfs is the host's `/`, is resolved
/// fully.
///
/// @param path Absolute, normalized path.
/// @param resolved_rootfs The rootfs with its links resolved.
/// @return The path to use.
/// @throws std::bad_alloc If memory runs out.
std::filesystem::path resolve_beside_rootfs(const std::filesystem::path &path,
                                            const std::filesystem::path &resolved_rootfs)
{
    if (resolved_rootfs != resolved_rootfs.root_path())
    {
        std::filesystem::path leading;
        for (const std::filesystem::path &component : path)
        {
            leading /= component;
            if (resolve_host_links(leading) == resolved_rootfs)
                return core::normal_path(resolved_rootfs / path.lexically_relative(leading));
        }
    }
    return resolve_host_links(path);
}

/// @brief Tells whether a directory recorded in a checkpoint is this run's.
///
/// @details Checkpoints written before normalize_build_options() resolved
/// links hold the paths as they were typed, links included; such a path is
/// still this run's when its links resolve to the same directory.
///
/// @param recorded Path from the checkpoint.
/// @param current Normalized path of this run.
/// @return True when both paths name the same directory.
/// @throws std::filesystem::filesystem_error If a relative path cannot be made absolute.
bool names_build_directory(const std::filesystem::path &recorded,
                           const std::filesystem::path &current)
{
    return core::normal_path(recorded) == core::normal_path(current) ||
           resolve_host_links(core::absolute_normal_path(recorded)) ==
               resolve_host_links(core::absolute_normal_path(current));
}
} // namespace

/// @brief Selects test commands according to the package's book and XML identifier.
///
/// @param node Package whose test steps may be executed.
/// @param test_level Test selection: none, critical, or all.
/// @return True when the node's test commands should run.
/// @throws std::runtime_error If test_level is not none, critical, or all.
bool should_run_tests_for_node(const core::PackageNode &node, std::string_view test_level)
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
        throw std::runtime_error("Invalid test level '" + std::string(test_level) +
                                 "': expected none, critical, or all");
    }

    if (node.book != core::BookSource::LFS && node.book != core::BookSource::MLFS)
    {
        return false;
    }

    const std::string_view xml_id(node.xml_id);
    if (xml_id.find("-pass1") != std::string_view::npos ||
        xml_id.find("-pass2") != std::string_view::npos)
    {
        return false;
    }

    constexpr std::array<std::string_view, 6> kCriticalPackages = {"glibc", "binutils", "gcc",
                                                                   "gmp",   "mpfr",     "mpc"};
    return std::ranges::any_of(kCriticalPackages, [xml_id](std::string_view package)
                               { return xml_id == package || xml_id.ends_with(package); });
}

/// @brief Normalizes build paths using the executor's rootfs and sources rules.
///
/// @details libarchive refuses to extract through a symbolic link anywhere in
/// the destination path (`/home -> var/home` on Fedora Atomic, a linked
/// `/mnt/lfs`), so the rootfs and the directories that sources are extracted
/// into have their links resolved here, before any build step runs; a part
/// of them inside the rootfs stays as written (resolve_beside_rootfs()).
///
/// @param opts Build options whose paths may be relative or use default sources.
/// @return Copy of the options with absolute, normalized paths.
/// @throws std::filesystem::filesystem_error If path normalization fails.
BuildOptions normalize_build_options(BuildOptions opts)
{
    const std::filesystem::path written_rootfs = core::absolute_normal_path(opts.rootfs_dir);
    opts.rootfs_dir = written_rootfs;
    const std::filesystem::path default_sources("/mnt/lfs/sources");
    if (core::normal_path(opts.sources_dir) == default_sources &&
        opts.target_mode == TargetMode::Live)
    {
        // Keep build trees out of the live system's own /sources (it may
        // hold the user's LFS sources); the sandbox binds this to /sources.
        opts.sources_dir = opts.rootfs_dir / "var" / "tmp" / "alfs-sources";
    }
    else if (core::normal_path(opts.sources_dir) == default_sources &&
             opts.rootfs_dir != std::filesystem::path("/mnt/lfs"))
    {
        opts.sources_dir = opts.rootfs_dir / "sources";
    }
    opts.sources_dir = core::absolute_normal_path(opts.sources_dir);
    opts.output_file = core::absolute_normal_path(opts.output_file);
    opts.log_dir = core::absolute_normal_path(opts.log_dir);
    opts.opt_blacklist_path = core::absolute_normal_path(opts.opt_blacklist_path);
    opts.temp_system_output = core::absolute_normal_path(opts.temp_system_output);
    opts.package_dir = core::absolute_normal_path(opts.package_dir);
    for (std::filesystem::path *optional :
         {&opts.cache_dir, &opts.source_cache_dir, &opts.build_tree_dir, &opts.ram_tree_dir})
    {
        if (!optional->empty())
            *optional = core::absolute_normal_path(*optional);
    }
    opts.rootfs_dir = resolve_host_links(written_rootfs);
    opts.sources_dir = resolve_beside_rootfs(opts.sources_dir, opts.rootfs_dir);
    for (std::filesystem::path *tree_root : {&opts.build_tree_dir, &opts.ram_tree_dir})
    {
        if (!tree_root->empty())
            *tree_root = resolve_beside_rootfs(*tree_root, opts.rootfs_dir);
    }
    return opts;
}

/// @brief Loads and validates an optional schema-v8 (or v7) checkpoint for an environment.
///
/// @param checkpoint_path Path to logs/build-state.json.
/// @param rootfs Target root filesystem used by the build.
/// @param sources Directory containing source files.
/// @param plan Global profile, architecture, and init-system settings.
/// @return Validated checkpoint data, or default empty state when no file exists.
/// @throws std::runtime_error If the checkpoint is unreadable, invalid, or mismatched.
BuildCheckpoint load_build_checkpoint(const std::filesystem::path &checkpoint_path,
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
    try
    {
        input >> checkpoint;
        const int version = checkpoint.at("version").get<int>();
        if (version < kOldestBuildCheckpointVersion || version > kBuildCheckpointVersion)
        {
            throw std::runtime_error("Unsupported build checkpoint version in " +
                                     checkpoint_path.string());
        }
        if (!names_build_directory(checkpoint.at("rootfs").get<std::string>(), rootfs))
        {
            throw std::runtime_error("Build checkpoint belongs to a different root filesystem.");
        }
        if (!names_build_directory(checkpoint.at("sources").get<std::string>(), sources))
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
        progress.host_requirements_passed = checkpoint.at("host_requirements_passed").get<bool>();
        progress.bootstrap_completed = checkpoint.at("bootstrap_completed").get<bool>();
        progress.chroot_setup_completed = checkpoint.at("chroot_setup_completed").get<bool>();
        progress.system_config_completed = checkpoint.at("system_config_completed").get<bool>();
        progress.system_config_inputs = checkpoint.value("system_config_inputs", nlohmann::json());
        progress.temp_system_saved = core::json_bool(checkpoint, "temp_system_saved");
        progress.accounts_hash = core::json_string(checkpoint, "accounts_hash");
        progress.accounts_users_hash = core::json_string(checkpoint, "accounts_users_hash");
        progress.packages = checkpoint.at("packages");
    }
    catch (const nlohmann::json::exception &error)
    {
        throw std::runtime_error("Invalid build checkpoint " + checkpoint_path.string() + ": " +
                                 error.what());
    }
    return progress;
}

namespace
{
/// @brief One inspect_build_status() call: the normalized options, the checkpoint, and the
/// report built node by node.
class StatusInspection
{
public:
    /// @brief Normalizes the options and loads the checkpoint.
    /// @param plan Build plan to inspect; must outlive the inspection.
    /// @param opts Rootfs, sources, logs, test, and cascade options for the preview.
    /// @throws std::runtime_error If the checkpoint is invalid or belongs to another
    ///         environment, or the optimization blacklist cannot be loaded.
    StatusInspection(const core::BuildPlan &plan, const BuildOptions &opts);

    /// @brief Builds the report: the summary, then each node's action in execution order.
    /// @return The report; without nodes while the system configuration needs reconciling.
    /// @throws std::runtime_error If a step hash cannot be computed.
    BuildStatusReport run();

private:
    /// @brief A node's current inputs compared with its checkpoint entry.
    struct NodeComparison
    {
        /// @brief Whether the node's tests run with the effective test level.
        bool run_tests_for_node = false;
        /// @brief Checkpoint entry of the node, or an empty object.
        nlohmann::json previous_state;
        /// @brief Whether the checkpoint has an entry for the node.
        bool has_saved_node = false;
        /// @brief Environment preamble of a host step, part of its hashes.
        std::string inherited_env;
        /// @brief Current content hash of the node.
        std::string node_hash;
        /// @brief Whether a dependency is rebuilt and cascading is on.
        bool dependency_rebuilt = false;
        /// @brief Whether the tests were off for the saved build and are on now.
        bool run_tests_enabled = false;
        /// @brief Whether the saved build completed with the same hash and tests.
        bool unchanged_completed = false;
    };

    /// @brief Copies the plan's and the checkpoint's summary into the report.
    /// @throws std::bad_alloc If the names cannot be copied.
    void fill_summary();

    /// @brief Compares a node's current inputs with its checkpoint entry.
    /// @param node_id Node identifier.
    /// @param node Node of the plan.
    /// @param effective_node The node with its optimization flags, which are hashed.
    /// @return The comparison.
    /// @throws std::runtime_error If the node hash cannot be computed.
    [[nodiscard]] NodeComparison compare_node(const std::string &node_id,
                                              const core::PackageNode &node,
                                              const core::PackageNode &effective_node) const;

    /// @brief Explains a rebuild: changed inputs or test setting, an unfinished build, and
    /// the rebuilt dependencies.
    /// @param node Node of the plan.
    /// @param comparison Comparison with the checkpoint.
    /// @param node_status Receives the reasons.
    /// @throws std::bad_alloc If the reasons cannot be stored.
    void add_rebuild_reasons(const core::PackageNode &node, const NodeComparison &comparison,
                             BuildNodeStatus &node_status) const;

    /// @brief Chooses whether a node is skipped, built, or rebuilt, and counts it.
    /// @param node_id Node identifier.
    /// @param node Node of the plan.
    /// @param comparison Comparison with the checkpoint.
    /// @param node_status Receives the action, the reasons, and the completed units of a skip.
    /// @throws std::bad_alloc If the lists cannot grow.
    void choose_action(const std::string &node_id, const core::PackageNode &node,
                       const NodeComparison &comparison, BuildNodeStatus &node_status);

    /// @brief Adds a node's status to the report.
    /// @param node_id Node identifier.
    /// @throws std::runtime_error If a hash cannot be computed.
    void inspect_node(const std::string &node_id);

    const core::BuildPlan &plan_;
    BuildOptions normalized_;
    BuildCheckpoint checkpoint_;
    OptimizationPolicy optimization_policy_;
    std::string effective_test_level_;
    BuildStatusReport report_;
    /// @brief Nodes built or rebuilt so far, in execution order.
    std::vector<std::string> rebuilt_nodes_;
};

StatusInspection::StatusInspection(const core::BuildPlan &plan, const BuildOptions &opts)
    : plan_(plan)
    , normalized_(normalize_build_options(opts))
    , checkpoint_(load_build_checkpoint(normalized_.log_dir / "build-state.json",
                                        normalized_.rootfs_dir, normalized_.sources_dir, plan))
    , optimization_policy_(normalized_)
    , effective_test_level_(normalized_.test_level == "none" && normalized_.run_tests
                                ? "all"
                                : normalized_.test_level)
{
}

BuildStatusReport StatusInspection::run()
{
    fill_summary();
    if (checkpoint_.system_config_completed)
    {
        report_.system_config_reconciliation = system_configuration_reconciliation(
            checkpoint_.system_config_inputs, system_configuration_inputs(plan_));
        if (!report_.system_config_reconciliation.empty())
        {
            report_.system_config_completed = false;
            return std::move(report_);
        }
    }

    for (const std::string &node_id : plan_.execution_order)
        inspect_node(node_id);
    return std::move(report_);
}

void StatusInspection::fill_summary()
{
    report_.distro_name = plan_.distro_name;
    report_.profile = plan_.profile;
    report_.target_arch = plan_.target_arch;
    report_.init_system = plan_.init_system;
    report_.checkpoint_exists = checkpoint_.exists;
    report_.host_requirements_passed = checkpoint_.host_requirements_passed;
    report_.bootstrap_completed = checkpoint_.bootstrap_completed;
    report_.chroot_setup_completed = checkpoint_.chroot_setup_completed;
    report_.system_config_completed = checkpoint_.system_config_completed;
    report_.total = plan_.execution_order.size();
    report_.total_estimated_sbu = plan_.total_estimated_sbu();
    report_.total_estimated_disk_mb = plan_.total_estimated_disk_mb();
}

StatusInspection::NodeComparison
StatusInspection::compare_node(const std::string &node_id, const core::PackageNode &node,
                               const core::PackageNode &effective_node) const
{
    const bool run_tests_for_node =
        should_run_tests_for_node(effective_node, effective_test_level_);
    const nlohmann::json previous_state = saved_node_state(checkpoint_.packages, node_id);
    const bool has_saved_node = checkpoint_.packages.contains(node_id);
    const std::string effective_env_preamble =
        node.env_preamble.empty() ? plan_.host_cross_env_script : node.env_preamble;
    const std::string inherited_env =
        node.context == core::ExecContext::HostCrossUser ? effective_env_preamble : std::string{};
    const std::string node_hash = effective_node.compute_node_hash(inherited_env);
    const bool dependency_rebuilt =
        normalized_.cascade_rebuild &&
        std::ranges::any_of(
            node.resolved_dependencies, [&](const std::string &dependency)
            { return std::ranges::find(rebuilt_nodes_, dependency) != rebuilt_nodes_.end(); });
    const bool run_tests_enabled =
        has_saved_node && !core::json_bool(previous_state, "run_tests") && run_tests_for_node;
    const bool unchanged_completed =
        has_saved_node && is_unchanged_completed(previous_state, node_hash, run_tests_for_node);
    return NodeComparison{.run_tests_for_node = run_tests_for_node,
                          .previous_state = previous_state,
                          .has_saved_node = has_saved_node,
                          .inherited_env = inherited_env,
                          .node_hash = node_hash,
                          .dependency_rebuilt = dependency_rebuilt,
                          .run_tests_enabled = run_tests_enabled,
                          .unchanged_completed = unchanged_completed};
}

void StatusInspection::add_rebuild_reasons(const core::PackageNode &node,
                                           const NodeComparison &comparison,
                                           BuildNodeStatus &node_status) const
{
    if (core::json_string(comparison.previous_state, "node_hash") != comparison.node_hash)
    {
        node_status.reasons.emplace_back("build inputs changed");
    }
    if (comparison.run_tests_enabled)
    {
        node_status.reasons.emplace_back("tests enabled");
    }
    else if (core::json_bool(comparison.previous_state, "run_tests") !=
             comparison.run_tests_for_node)
    {
        node_status.reasons.emplace_back("test setting changed");
    }
    if (core::json_string(comparison.previous_state, "status") != "completed")
    {
        node_status.reasons.emplace_back("previous build incomplete/failed");
    }
    if (comparison.dependency_rebuilt)
    {
        for (const std::string &dependency : node.resolved_dependencies)
        {
            if (std::ranges::find(rebuilt_nodes_, dependency) != rebuilt_nodes_.end())
            {
                node_status.reasons.emplace_back("dependency " + dependency + " changed");
            }
        }
    }
}

void StatusInspection::choose_action(const std::string &node_id, const core::PackageNode &node,
                                     const NodeComparison &comparison, BuildNodeStatus &node_status)
{
    if (comparison.unchanged_completed && !comparison.dependency_rebuilt)
    {
        node_status.action = BuildNodeAction::Skip;
        node_status.completed_units = node_status.total_units;
        ++report_.skip_count;
    }
    else if (!comparison.has_saved_node)
    {
        node_status.action = BuildNodeAction::Build;
        ++report_.build_count;
        rebuilt_nodes_.push_back(node_id);
    }
    else
    {
        node_status.action = BuildNodeAction::Rebuild;
        add_rebuild_reasons(node, comparison, node_status);
        ++report_.rebuild_count;
        rebuilt_nodes_.push_back(node_id);
    }
}

void StatusInspection::inspect_node(const std::string &node_id)
{
    const core::PackageNode &node = plan_.nodes.at(node_id);
    const std::optional<core::PackageNode> optimized_node = optimization_policy_.apply(node);
    const core::PackageNode &effective_node = optimized_node ? *optimized_node : node;
    const NodeComparison comparison = compare_node(node_id, node, effective_node);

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
        node_status.total_units = static_cast<std::size_t>(
            std::count_if(node.steps.begin(), node.steps.end(),
                          [](const core::BuildStep &step) { return !step.resume_unit.empty(); }));
    }

    choose_action(node_id, node, comparison, node_status);

    if (node_status.has_resume_units && node_status.action != BuildNodeAction::Skip)
    {
        node_status.completed_units = completed_unit_prefix(
            effective_node, comparison.previous_state, comparison.inherited_env);
        if (comparison.dependency_rebuilt || comparison.run_tests_enabled)
        {
            node_status.completed_units = 0;
        }
    }

    if (node_status.action != BuildNodeAction::Skip)
    {
        report_.remaining_estimated_sbu += node.estimated_sbu;
        report_.remaining_estimated_disk_mb += node.estimated_disk_mb;
    }
    if (report_.next_node_id.empty() && node_status.action != BuildNodeAction::Skip)
    {
        report_.next_node_id = node_id;
    }
    report_.nodes.push_back(std::move(node_status));
}
} // namespace

/// @brief Inspects checkpoint state and predicts each node's resume action.
///
/// @param plan Build plan to inspect in execution order.
/// @param opts Rootfs, sources, logs, test, and cascade options for the preview.
/// @return Structured build progress and resume-action report.
/// @throws std::runtime_error If a checkpoint is invalid or belongs to another environment.
BuildStatusReport inspect_build_status(const core::BuildPlan &plan, const BuildOptions &opts)
{
    StatusInspection inspection(plan, opts);
    return inspection.run();
}

/// @brief Formats a build-status report for terminal output.
///
/// @param report Status report produced by inspect_build_status.
/// @param verbose Whether to include every skipped node.
/// @return Human-readable status, estimate summaries, and node table.
/// @throws std::runtime_error If formatting fails.
std::string package_file_id(std::string_view node_id)
{
    std::string result;
    result.reserve(node_id.size());
    for (const unsigned char character : node_id)
    {
        result.push_back(std::isalnum(character) != 0 || character == '-' || character == '_'
                             ? static_cast<char>(character)
                             : '-');
    }
    return result.empty() ? "package" : result;
}

std::filesystem::path package_log_path(const std::filesystem::path &log_dir,
                                       std::string_view node_id)
{
    return log_dir / "packages" / (package_file_id(node_id) + ".log");
}

std::string format_build_status(const BuildStatusReport &report, bool verbose)
{
    std::ostringstream output;
    output << "Build status: " << report.distro_name << "\n"
           << "Profile: " << report.profile << " | Target architecture: " << report.target_arch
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
    if (!report.system_config_reconciliation.empty())
    {
        output << "  [BLOCKED] System configuration: reconciliation required\n"
               << report.system_config_reconciliation << "\n"
               << "Resume blocked; package predictions unavailable until reconciliation.\n";
        return output.str();
    }
    phase("System configuration", report.system_config_completed);
    output << "Summary: Skip " << report.skip_count << " | Build " << report.build_count
           << " | Rebuild " << report.rebuild_count << " | Total " << report.total << "\n";
    output << std::fixed << std::setprecision(1) << "Estimated SBU: " << report.total_estimated_sbu
           << " total | " << report.remaining_estimated_sbu << " remaining\n";
    output << "Estimated disk: " << format_disk_estimate(report.total_estimated_disk_mb)
           << " total | " << format_disk_estimate(report.remaining_estimated_disk_mb)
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
            output << " [" << node.completed_units << "/" << node.total_units << " units]";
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
