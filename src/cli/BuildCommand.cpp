#include "alfs/core/Accounts.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `build`.
struct BuildCommandOptions
{
    /// @brief Values of the options described by `core::build_command_spec()`.
    core::OptionValues values;
    runner::BuildOptions build;
};

/// @brief Copies the options that do not depend on `distro.toml` into the build options.
/// @param options Parsed options.
/// @throws None.
void apply_command_line(BuildCommandOptions &options)
{
    const core::OptionValues &values = options.values;
    runner::BuildOptions &build = options.build;
    build.rootfs_dir = core::normal_path(values.text("rootfs"));
    build.opt_blacklist_path = core::locate_rules_file(values.text("opt-blacklist"));
    build.output_file = values.text("output");
    build.break_at = values.text("break-at");
    build.del_la_files = values.flag("del-la-files");
    build.adaptive_jobs = values.flag("adaptive-jobs");
    build.memory_reserve_mb = values.integer("memory-reserve", 2048);
    build.strip_binaries = values.flag("strip");
    build.save_temp_system = values.flag("save-temp-system");
    build.keep_build_trees = values.list("keep-build-tree");
    build.dry_run = values.flag("dry-run");
    build.offline = values.flag("offline");
    build.verbose = values.flag("verbose");
    build.resume = values.flag("resume");
    build.accept_system_config = values.flag("accept-system-config");
    build.cascade_rebuild = !values.flag("no-cascade");
    if (values.given("cache-dir"))
    {
        build.cache_dir = values.text("cache-dir");
    }
    if (values.given("source-cache-dir"))
    {
        build.source_cache_dir = values.text("source-cache-dir");
    }
    if (values.given("test-level"))
    {
        build.test_level = values.text("test-level");
    }
    if (values.given("temp-system-output"))
    {
        build.temp_system_output = values.text("temp-system-output");
    }
}

/// @brief Fills unset build options from an existing configuration file.
///
/// @param options Parsed options; command-line values take precedence.
/// @param config Loaded distribution configuration.
/// @throws std::runtime_error If a configured format or method is invalid.
void apply_config_defaults(BuildCommandOptions &options, const core::DistroConfig &config)
{
    const core::OptionValues &values = options.values;
    runner::BuildOptions &build = options.build;
    const int jobs = values.integer("jobs", 0);
    build.jobs = jobs > 0 ? jobs : config.jobs;
    build.explicit_install_packages = config.selected_packages;
    if (!values.given("test-level") && !values.flag("tests"))
    {
        build.test_level = config.test_level;
    }
    build.del_la_files = config.del_la_files || build.del_la_files;
    build.adaptive_jobs = config.adaptive_jobs || build.adaptive_jobs;
    if (!values.given("memory-reserve"))
    {
        build.memory_reserve_mb = config.memory_reserve_mb;
    }
    apply_build_tree_placement(values.text("build-tree"), values.text("build-tree-dir"), config,
                               build);
    build.strip_binaries = config.strip_binaries || build.strip_binaries;
    build.save_temp_system = config.save_temp_system || build.save_temp_system;
    if (!values.given("temp-system-output"))
    {
        build.temp_system_output = config.temp_system_output;
    }
    build.track_files = config.track_files && !values.flag("no-track-files");
    build.tracking_method = runner::parse_tracking_method(
        values.given("track-method") ? values.text("track-method") : config.track_method);
    build.package_format = runner::parse_package_format(
        values.given("package-format") ? values.text("package-format") : config.package_format);
    build.package_dir =
        values.given("package-dir") ? values.text("package-dir") : config.package_dir;
    // A dry run compiles nothing, so it does not need a host that can build the target CPU.
    const auto optimization = configured_optimization_flags(
        config, build.dry_run ? TargetCpuCheck::None : TargetCpuCheck::Host);
    build.cflags = optimization.cflags;
    build.cxxflags = optimization.cxxflags;
    build.ldflags = optimization.ldflags;
    build.rustflags = optimization.rustflags;
    if (!values.given("cache-dir"))
    {
        build.cache_dir = config.cache_dir;
    }
    if (!values.given("source-cache-dir"))
    {
        build.source_cache_dir = config.source_cache_dir;
    }
    build.mirrors = config.mirrors;
    build.firmware = config.firmware;
    build.accounts = config.accounts;
    build.download_retries = config.download_retries;
    build.download_timeout = config.download_timeout;
    // Command-line --keep-build-tree entries add to the configured ones.
    build.keep_build_trees.insert(build.keep_build_trees.begin(), config.keep_build_trees.begin(),
                                  config.keep_build_trees.end());
}

/// @brief Applies only the command-line build options when no configuration exists.
///
/// @param options Parsed options.
/// @throws std::runtime_error If a format or method is invalid.
void apply_command_line_only(BuildCommandOptions &options)
{
    const core::OptionValues &values = options.values;
    runner::BuildOptions &build = options.build;
    const int jobs = values.integer("jobs", 0);
    if (jobs > 0)
    {
        build.jobs = jobs;
    }
    build.track_files = !values.flag("no-track-files");
    if (values.given("track-method"))
    {
        build.tracking_method = runner::parse_tracking_method(values.text("track-method"));
    }
    if (values.given("package-format"))
    {
        build.package_format = runner::parse_package_format(values.text("package-format"));
    }
    if (values.given("package-dir"))
    {
        build.package_dir = values.text("package-dir");
    }
    // --build-tree and --build-tree-dir work without a configuration file too.
    apply_build_tree_placement(values.text("build-tree"), values.text("build-tree-dir"),
                               core::DistroConfig{}, build);
}

/// @brief Executes a build plan into a staged target root filesystem.
///
/// @details `SIGINT` stops the run safely and `SIGUSR1` stops it after the current package
/// (see `runner::install_build_signal_handlers`); both leave a checkpoint for `--resume`.
/// @param options Parsed options.
/// @return 0 when every node succeeded or a breakpoint was reached, otherwise 1.
/// @throws std::runtime_error If the plan, configuration, or host is unusable.
int run_build(BuildCommandOptions &options)
{
    runner::BuildOptions &build = options.build;
    apply_command_line(options);
    const std::string config_path = options.values.text("config");
    core::DistroConfig config;
    if (config_file_present(options.values))
    {
        config = load_distro_config(config_path);
        apply_config_defaults(options, config);
    }
    else
    {
        apply_command_line_only(options);
    }
    if (options.values.flag("tests"))
    {
        build.test_level = "all";
    }
    build.run_tests = build.test_level != "none";
    // A full build always creates a staged tree, never the running system.
    build.target_mode = runner::resolve_target_mode(build.rootfs_dir, false);
    // Checked before the host tools and the lock, so a refused build touches nothing.
    core::BuildPlan plan = core::load_build_plan(options.values.text("plan"));
    config.apply_system_overrides(plan.system);
    if (const auto problem = core::missing_root_password(plan, build.accounts))
    {
        // A dry run builds nothing, so it only warns.
        if (!build.dry_run)
            throw std::runtime_error(*problem);
        std::cerr << "Warning: " << *problem << "\n";
    }
    if (!build.dry_run)
    {
        // A plan for another architecture would fail at its first step.
        require_host_builds_arch(plan.target_arch, false, !options.values.flag("skip-tool-check"));
    }
    if (!build.dry_run && !options.values.flag("skip-tool-check"))
    {
        require_host_tools(false);
    }
    std::optional<runner::TargetLock> target_lock;
    if (!build.dry_run)
    {
        target_lock.emplace(build.rootfs_dir);
    }
    runner::install_build_signal_handlers();
    runner::Executor executor(build);
    return executor.execute_plan(plan) ? 0 : 1;
}
} // namespace

Command register_build_command(CLI::App &app)
{
    auto options = std::make_shared<BuildCommandOptions>();
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::build_command_spec(), values);
    return {.subcommand = command,
            .run = [options, values]
            {
                options->values = *values;
                return run_build(*options);
            }};
}

} // namespace alfs::cli
