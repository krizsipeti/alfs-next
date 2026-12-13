#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `status`.
struct StatusOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string plan_dir = "build-plan";
    std::string log_dir = "./logs";
    runner::BuildOptions build;
    bool tests = false;
    bool no_cascade = false;
    bool verbose = false;
    CLI::Option *test_level_option = nullptr;
};

/// @brief Prints build progress and what `build --resume` would do next.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan or configuration cannot be read.
int run_status(StatusOptions &options)
{
    runner::BuildOptions &build = options.build;
    build.cascade_rebuild = !options.no_cascade;
    if (std::filesystem::exists(options.config_path))
    {
        const auto config = core::DistroConfig::load_from_file(options.config_path);
        if (options.test_level_option->count() == 0 && !options.tests)
        {
            build.test_level = config.test_level;
        }
        const auto optimization = config.effective_optimization_flags();
        build.cflags = optimization.cflags;
        build.cxxflags = optimization.cxxflags;
        build.ldflags = optimization.ldflags;
        build.rustflags = optimization.rustflags;
    }
    if (options.tests)
    {
        build.test_level = "all";
    }
    build.run_tests = build.test_level != "none";
    build.log_dir = options.log_dir;
    const auto plan = core::load_build_plan(options.plan_dir);
    const auto report = runner::inspect_build_status(plan, build);
    std::cout << runner::format_build_status(report, options.verbose);
    return 0;
}
} // namespace

Command register_status_command(CLI::App &app)
{
    auto options = std::make_shared<StatusOptions>();
    runner::BuildOptions &build = options->build;
    CLI::App *command =
        app.add_subcommand("status", "Inspect build progress and preview --resume actions");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("-c,--config", options->config_path,
                        "Optional configuration for default test level");
    command->add_option("--rootfs", build.rootfs_dir, "Target LFS rootfs directory");
    command->add_option("--logs", options->log_dir, "Directory containing build-state.json");
    command->add_option("--opt-blacklist", build.opt_blacklist_path,
                        "TOML package list that disables optimization flags");
    options->test_level_option = command
                                     ->add_option("--test-level", build.test_level,
                                                  "Preview package tests: none, critical, or all")
                                     ->check(test_level_validator());
    command->add_flag("--tests", options->tests, "Shorthand for --test-level all");
    command->add_flag("--no-cascade", options->no_cascade,
                      "Preview without rebuilding dependent packages");
    command->add_flag("-v,--verbose", options->verbose, "List all nodes, including skipped nodes");
    return {command, [options] { return run_status(*options); }};
}

} // namespace alfs::cli
