#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/ReportJson.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Builds the preview options of `status` from its parsed values and `distro.toml`.
/// @param values Values of the options described by `core::status_command_spec()`.
/// @return Build options as `build --resume` would use them.
/// @throws std::runtime_error If the configuration cannot be read.
runner::BuildOptions status_build_options(const core::OptionValues &values)
{
    runner::BuildOptions build;
    build.rootfs_dir = core::normal_path(values.text("rootfs"));
    build.log_dir = values.text("logs");
    build.opt_blacklist_path = core::locate_rules_file(values.text("opt-blacklist"));
    build.cascade_rebuild = !values.flag("no-cascade");
    if (values.given("test-level"))
    {
        build.test_level = values.text("test-level");
    }
    const std::string config_path = values.text("config");
    if (config_file_present(values))
    {
        const auto config = load_distro_config(config_path);
        if (!values.given("test-level") && !values.flag("tests"))
        {
            build.test_level = config.test_level;
        }
        const auto optimization = configured_optimization_flags(config, TargetCpuCheck::None);
        build.cflags = optimization.cflags;
        build.cxxflags = optimization.cxxflags;
        build.ldflags = optimization.ldflags;
        build.rustflags = optimization.rustflags;
    }
    if (values.flag("tests"))
    {
        build.test_level = "all";
    }
    build.run_tests = build.test_level != "none";
    return build;
}

/// @brief Prints build progress and what `build --resume` would do next, and writes the
///        report as a `build_status` event.
/// @param values Parsed option values.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan or configuration cannot be read.
int run_status(const core::OptionValues &values)
{
    const runner::BuildOptions build = status_build_options(values);
    const auto plan = core::load_build_plan(values.text("plan"));
    const auto report = runner::inspect_build_status(plan, build);
    std::cout << runner::format_build_status(report, values.flag("verbose"));
    runner::EventStream::process().emit(
        {{"event", "build_status"}, {"report", runner::build_status_to_json(report)}});
    return 0;
}
} // namespace

Command register_status_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::status_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_status(*values); }};
}

} // namespace alfs::cli
