#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/ReportJson.hpp"

#include <iostream>
#include <memory>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Prints actual vs. estimated SBU and disk usage from the build logs, and writes the
///        report as a `build_report` event.
/// @param values Values of the options described by `core::report_command_spec()`.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan or build state cannot be read.
int run_report(const core::OptionValues &values)
{
    runner::BuildOptions build;
    build.rootfs_dir = core::normal_path(values.text("rootfs"));
    build.log_dir = values.text("logs");
    const auto plan = core::load_build_plan(values.text("plan"));
    const auto report = runner::generate_build_report(plan, build);
    std::cout << runner::format_build_report(report, values.flag("all"));
    runner::EventStream::process().emit(
        {{"event", "build_report"}, {"report", runner::build_report_to_json(report)}});
    return 0;
}
} // namespace

Command register_report_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::report_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_report(*values); }};
}

} // namespace alfs::cli
