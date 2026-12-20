#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/RootfsDeploy.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{
namespace
{
/// @brief Lists what a deployment changed, for the summary event and the console.
/// @param result Deployment result.
/// @param dry_run Whether nothing was written.
/// @return Label and value pairs.
/// @throws None.
std::vector<std::pair<std::string, std::string>> deploy_items(const runner::DeployResult &result,
                                                              bool dry_run)
{
    const std::string prefix = dry_run ? "Would write" : "Written";
    return {{prefix + " files", std::to_string(result.copied_files)},
            {prefix + " data",
             runner::format_memory_kb(static_cast<std::int64_t>(result.copied_bytes / 1024))},
            {"Unchanged files", std::to_string(result.unchanged_files)},
            {"New directories", std::to_string(result.created_directories)},
            {"Links", std::to_string(result.links + result.hard_links)},
            {dry_run ? "Would remove" : "Removed", std::to_string(result.removed)}};
}

/// @brief Deploys a staged rootfs onto its mounted target.
///
/// @details Without `--dry-run` it must run as root: the target gets the
/// owners recorded while building, which only root can set. The source rootfs
/// has a shared lock against builds, and the destination has an exclusive lock
/// against concurrent deployments.
///
/// @param values Values of the options described by `core::deploy_command_spec()`.
/// @return Exit code 0.
/// @throws std::runtime_error If the target is refused or a file cannot be copied.
int run_deploy(const core::OptionValues &values)
{
    runner::DeployOptions options;
    options.rootfs = core::normal_path(values.text("rootfs"));
    options.target = values.text("to");
    options.log_dir = values.text("logs");
    options.sources_dir = options.rootfs / "sources";
    options.remove_extra = values.flag("delete");
    options.dry_run = values.flag("dry-run");
    options.force = values.flag("force");
    options.require_mount = !values.flag("allow-unmounted");
    if (!options.dry_run && ::geteuid() != 0)
        throw std::runtime_error("deploy sets the owners recorded while building, which needs "
                                 "root: run it with sudo, or use --dry-run");
    // Refuse a bad target before TargetLock's exclusive mode could create it.
    runner::check_deploy_target(options);
    // A build changing the rootfs meanwhile would deploy a half-installed package.
    const runner::TargetLock target_lock(options.rootfs, runner::TargetLockMode::Shared);
    // Readers may share the source, but only one deployment may change a destination.
    const runner::TargetLock destination_lock(options.target, runner::TargetLockMode::Exclusive);
    runner::EventStream &events = runner::EventStream::process();
    events.step("deploy", "Deploy " + options.rootfs.string() + " to " + options.target.string(),
                "running", "");
    const runner::DeployResult result = runner::deploy_rootfs(options);
    events.step("deploy", "Deploy " + options.rootfs.string() + " to " + options.target.string(),
                "ok", std::to_string(result.copied_files) + " files written");
    const std::vector<std::pair<std::string, std::string>> items =
        deploy_items(result, options.dry_run);
    for (const auto &[label, value] : items)
        std::cout << "[DEPLOY] " << label << ": " << value << '\n';
    std::vector<std::string> warnings;
    warnings.reserve(result.skipped.size() + result.kept_mounts.size());
    for (const std::string &skipped : result.skipped)
        warnings.push_back("Skipped special file " + skipped);
    for (const std::string &mount : result.kept_mounts)
        warnings.push_back("--delete left the mounted file system " + mount + " alone");
    events.summary(options.dry_run ? "Deployment preview" : "Deployed the rootfs", items, warnings);
    return 0;
}
} // namespace

Command register_deploy_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::deploy_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_deploy(*values); }};
}

} // namespace alfs::cli
