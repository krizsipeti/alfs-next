#include "alfs/core/CommandCatalog.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/HostTools.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Names a check status for the event stream.
/// @param status Check outcome.
/// @return `ok`, `warning`, or `failed`.
/// @throws None.
std::string_view check_status_name(runner::CheckStatus status)
{
    switch (status)
    {
    case runner::CheckStatus::Ok:
        return "ok";
    case runner::CheckStatus::Warning:
        return "warning";
    default:
        return "failed";
    }
}

/// @brief Builds the host-check options from the parsed `doctor` options.
/// @param options Parsed options (see `core::doctor_command_spec`).
/// @return Check options.
/// @throws std::runtime_error If a feature name is invalid.
runner::HostCheckOptions make_check_options(const core::OptionValues &options)
{
    const bool live = options.flag("live");
    runner::HostCheckOptions check_options;
    check_options.rootless = !live;
    check_options.functional = !options.flag("no-probe");
    if (options.flag("all"))
    {
        check_options.features = {runner::ToolFeature::Core, runner::ToolFeature::Overlay,
                                  runner::ToolFeature::Fetch, runner::ToolFeature::Image,
                                  runner::ToolFeature::Live};
    }
    else if (const std::vector<std::string> features = options.list("feature"); !features.empty())
    {
        check_options.features.clear();
        for (const std::string &feature : features)
        {
            check_options.features.insert(runner::parse_tool_feature(feature));
        }
    }
    if (live)
    {
        check_options.features.insert(runner::ToolFeature::Live);
    }
    return check_options;
}

/// @brief Checks host programs, versions, and kernel features and prints the results.
///
/// @details Each result is also written as a `step` event to the `--events` stream.
///
/// @param options Parsed options.
/// @return 0 when every required check passed, otherwise 1.
/// @throws std::runtime_error If a feature name is invalid.
int run_doctor(const core::OptionValues &options)
{
    const auto results = runner::run_host_checks(make_check_options(options));
    runner::EventStream &events = runner::EventStream::process();
    for (const runner::HostCheckResult &result : results)
    {
        const std::string id =
            std::string(runner::tool_feature_name(result.feature)) + "/" + result.label;
        events.step(id, result.label, check_status_name(result.status), result.detail);
    }
    std::cout << runner::format_host_checks(results);
    return runner::host_checks_passed(results) ? 0 : 1;
}
} // namespace

Command register_doctor_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::doctor_command_spec(), options);
    return {command, [options] { return run_doctor(*options); }};
}

} // namespace alfs::cli
