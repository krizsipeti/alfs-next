#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/Executor.hpp"

#include <iostream>
#include <memory>
#include <string>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `report`.
struct ReportOptions
{
    std::string plan_dir = "build-plan";
    std::string log_dir = "./logs";
    runner::BuildOptions build;
    bool all_nodes = false;
};

/// @brief Prints actual vs. estimated SBU and disk usage from the build logs.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan or build state cannot be read.
int run_report(ReportOptions &options)
{
    options.build.log_dir = options.log_dir;
    const auto plan = core::load_build_plan(options.plan_dir);
    const auto report = runner::generate_build_report(plan, options.build);
    std::cout << runner::format_build_report(report, options.all_nodes);
    return 0;
}
} // namespace

Command register_report_command(CLI::App &app)
{
    auto options = std::make_shared<ReportOptions>();
    CLI::App *command = app.add_subcommand(
        "report", "Generate an actual vs. estimated SBU and disk-space report from build logs");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("--rootfs", options->build.rootfs_dir, "Target LFS rootfs directory");
    command->add_option("--logs", options->log_dir, "Directory containing build-state.json");
    command->add_flag("-a,--all", options->all_nodes, "Show all nodes in execution order");
    return {command, [options] { return run_report(*options); }};
}

} // namespace alfs::cli
