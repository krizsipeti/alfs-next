#include "alfs/runner/HostTools.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `doctor`.
struct DoctorOptions
{
    std::vector<std::string> features;
    bool all = false;
    bool live = false;
    bool no_probe = false;
};

/// @brief Checks host programs, versions, and kernel features and prints the results.
/// @param options Parsed options.
/// @return 0 when every required check passed, otherwise 1.
/// @throws std::runtime_error If a feature name is invalid.
int run_doctor(const DoctorOptions &options)
{
    runner::HostCheckOptions check_options;
    check_options.rootless = !options.live;
    check_options.functional = !options.no_probe;
    if (options.all)
    {
        check_options.features = {runner::ToolFeature::Core, runner::ToolFeature::Overlay,
                                  runner::ToolFeature::Fetch, runner::ToolFeature::Image,
                                  runner::ToolFeature::Live};
    }
    else if (!options.features.empty())
    {
        check_options.features.clear();
        for (const std::string &feature : options.features)
        {
            check_options.features.insert(runner::parse_tool_feature(feature));
        }
    }
    if (options.live)
    {
        check_options.features.insert(runner::ToolFeature::Live);
    }
    const auto results = runner::run_host_checks(check_options);
    std::cout << runner::format_host_checks(results);
    return runner::host_checks_passed(results) ? 0 : 1;
}
} // namespace

Command register_doctor_command(CLI::App &app)
{
    auto options = std::make_shared<DoctorOptions>();
    CLI::App *command = app.add_subcommand(
        "doctor", "Check the host programs, versions, and kernel features alfs-next needs");
    command
        ->add_option("--feature", options->features,
                     "Feature to check: core, overlay, fetch, image, live "
                     "(default: core, overlay, fetch)")
        ->check(
            CLI::IsMember(std::vector<std::string>{"core", "overlay", "fetch", "image", "live"}));
    command->add_flag("--all", options->all, "Check every feature");
    command->add_flag("--live", options->live,
                      "Check for live mode (running system, root) instead of rootless builds");
    command->add_flag("--no-probe", options->no_probe,
                      "Only look for programs; do not start test sandboxes");
    return {command, [options] { return run_doctor(*options); }};
}

} // namespace alfs::cli
