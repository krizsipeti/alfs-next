#include "alfs/runner/Executor.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `build`.
struct BuildCommandOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string plan_dir = "build-plan";
    runner::BuildOptions build;
    int jobs = 0;
    bool tests = false;
    bool no_cascade = false;
    bool no_track_files = false;
    bool skip_tool_check = false;
    std::string track_method;
    std::string package_format;
    std::string package_dir;

    CLI::Option *cache_dir_option = nullptr;
    CLI::Option *test_level_option = nullptr;
    CLI::Option *temp_system_output_option = nullptr;
    CLI::Option *track_method_option = nullptr;
    CLI::Option *package_format_option = nullptr;
    CLI::Option *package_dir_option = nullptr;
};

/// @brief Fills unset build options from an existing configuration file.
///
/// @param options Parsed options; command-line values take precedence.
/// @param config Loaded distribution configuration.
/// @throws std::runtime_error If a configured format or method is invalid.
void apply_config_defaults(BuildCommandOptions &options, const core::DistroConfig &config)
{
    runner::BuildOptions &build = options.build;
    build.jobs = options.jobs > 0 ? options.jobs : config.jobs;
    build.explicit_install_packages = config.selected_packages;
    if (options.test_level_option->count() == 0 && !options.tests)
    {
        build.test_level = config.test_level;
    }
    build.del_la_files = config.del_la_files || build.del_la_files;
    build.strip_binaries = config.strip_binaries || build.strip_binaries;
    build.save_temp_system = config.save_temp_system || build.save_temp_system;
    if (options.temp_system_output_option->count() == 0)
    {
        build.temp_system_output = config.temp_system_output;
    }
    build.track_files = config.track_files && !options.no_track_files;
    build.tracking_method = runner::parse_tracking_method(
        options.track_method_option->count() > 0 ? options.track_method : config.track_method);
    build.package_format = runner::parse_package_format(options.package_format_option->count() > 0
                                                            ? options.package_format
                                                            : config.package_format);
    build.package_dir =
        options.package_dir_option->count() > 0 ? options.package_dir : config.package_dir;
    const auto optimization = config.effective_optimization_flags();
    build.cflags = optimization.cflags;
    build.cxxflags = optimization.cxxflags;
    build.ldflags = optimization.ldflags;
    build.rustflags = optimization.rustflags;
    if (options.cache_dir_option->count() == 0)
    {
        build.cache_dir = config.cache_dir;
    }
    build.source_cache_dir = config.source_cache_dir;
    build.mirrors = config.mirrors;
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
    runner::BuildOptions &build = options.build;
    if (options.jobs > 0)
    {
        build.jobs = options.jobs;
    }
    build.track_files = !options.no_track_files;
    if (options.track_method_option->count() > 0)
    {
        build.tracking_method = runner::parse_tracking_method(options.track_method);
    }
    if (options.package_format_option->count() > 0)
    {
        build.package_format = runner::parse_package_format(options.package_format);
    }
    if (options.package_dir_option->count() > 0)
    {
        build.package_dir = options.package_dir;
    }
}

/// @brief Executes a build plan into a staged target root filesystem.
/// @param options Parsed options.
/// @return 0 when every node succeeded, otherwise 1.
/// @throws std::runtime_error If the plan, configuration, or host is unusable.
int run_build(BuildCommandOptions &options)
{
    runner::BuildOptions &build = options.build;
    build.cascade_rebuild = !options.no_cascade;
    core::DistroConfig config;
    if (std::filesystem::exists(options.config_path))
    {
        config = core::DistroConfig::load_from_file(options.config_path);
        apply_config_defaults(options, config);
    }
    else
    {
        apply_command_line_only(options);
    }
    if (options.tests)
    {
        build.test_level = "all";
    }
    build.run_tests = build.test_level != "none";
    // A full build always creates a staged tree, never the running system.
    build.target_mode = runner::resolve_target_mode(build.rootfs_dir, false);
    if (!build.dry_run && !options.skip_tool_check)
    {
        require_host_tools(false);
    }
    std::optional<runner::TargetLock> target_lock;
    if (!build.dry_run)
    {
        target_lock.emplace(build.rootfs_dir);
    }
    core::BuildPlan plan = core::load_build_plan(options.plan_dir);
    config.apply_system_overrides(plan.system);
    runner::Executor executor(build);
    return executor.execute_plan(plan) ? 0 : 1;
}
} // namespace

Command register_build_command(CLI::App &app)
{
    auto options = std::make_shared<BuildCommandOptions>();
    runner::BuildOptions &build = options->build;
    CLI::App *command =
        app.add_subcommand("build", "Execute a build-plan directory inside isolated namespaces");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("-c,--config", options->config_path,
                        "Optional build configuration for default options");
    command->add_option("--rootfs", build.rootfs_dir, "Target LFS rootfs directory");
    options->cache_dir_option =
        command->add_option("--cache-dir", build.cache_dir,
                            "Optional directory for caching downloaded source archives");
    command->add_option("--opt-blacklist", build.opt_blacklist_path,
                        "TOML package list that disables optimization flags");
    command->add_option("--output", build.output_file, "Output rootfs archive (.tar.zst)");
    command->add_option("--break-at", build.break_at,
                        "Stop before this package node; resume later with --resume");
    options->test_level_option = command
                                     ->add_option("--test-level", build.test_level,
                                                  "Package tests to run: none, critical, or all")
                                     ->check(test_level_validator());
    command->add_option("-j,--jobs", options->jobs, "Parallel build jobs (overrides config)")
        ->check(CLI::PositiveNumber);
    command->add_flag("--tests", options->tests, "Shorthand for --test-level all");
    command->add_flag("--del-la-files", build.del_la_files,
                      "Delete obsolete .la files after successful chroot package builds");
    command->add_flag("--strip", build.strip_binaries,
                      "Strip debug symbols from binaries and libraries after the build");
    command->add_flag("--save-temp-system", build.save_temp_system,
                      "Save a temporary rootfs archive after Chapter 7 chroot setup");
    options->temp_system_output_option =
        command->add_option("--temp-system-output", build.temp_system_output,
                            "Output path for the temporary Chapter 7 system archive");
    command
        ->add_option("--keep-build-tree", build.keep_build_trees,
                     "Keep this package's build tree under /usr/src (node ID or name; "
                     "repeatable)")
        ->allow_extra_args(false);
    command->add_flag("--no-track-files", options->no_track_files,
                      "Disable per-package installed file tracking");
    options->track_method_option =
        command
            ->add_option(
                "--track-method", options->track_method,
                "File tracking method: auto (overlay when supported), overlay, or snapshot")
            ->check(track_method_validator());
    command->add_flag("--skip-tool-check", options->skip_tool_check,
                      "Do not check host programs before building (see 'doctor')");
    options->package_format_option =
        command->add_option("--package-format", options->package_format,
                            "Binary package format (none, tar.zst, deb, pacman)");
    options->package_dir_option = command->add_option(
        "--package-dir", options->package_dir, "Output directory for generated binary packages");
    command->add_flag("--dry-run", build.dry_run, "Print commands without executing");
    command->add_flag("--verbose", build.verbose,
                      "Stream full build command output to the terminal");
    command->add_flag("--resume", build.resume,
                      "Resume from completed build nodes in logs/build-state.json");
    command->add_flag("--no-cascade", options->no_cascade,
                      "Do not rebuild dependent packages when a dependency changes");
    return {command, [options] { return run_build(*options); }};
}

} // namespace alfs::cli
