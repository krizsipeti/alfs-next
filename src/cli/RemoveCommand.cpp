#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `remove`.
struct RemoveOptions
{
    std::vector<std::string> packages;
    std::filesystem::path rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
    bool live = false;
    runner::RemovalOptions removal;
};

/// @brief Prints the warnings, forced blockers, and extra nodes of a removal plan.
/// @param removal Planned removal.
/// @throws None.
void print_removal_plan(const runner::RemovalPlan &removal)
{
    for (const std::string &warning : removal.warnings)
    {
        std::cerr << "[WARN] " << warning << '\n';
    }
    for (const auto &[target, dependents] : removal.blockers)
    {
        std::cerr << "[WARN] --force: " << target << " is still needed by";
        for (const std::string &dependent : dependents)
        {
            std::cerr << ' ' << dependent;
        }
        std::cerr << '\n';
    }
    for (const std::string &node_id : removal.cascaded)
    {
        std::cout << "[DEPENDENT] " << node_id << " will be removed too\n";
    }
    for (const std::string &node_id : removal.orphans)
    {
        std::cout << "[ORPHAN]    " << node_id << " is no longer needed\n";
    }
}

/// @brief Uninstalls packages from a target using their file manifests.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the target is locked, unreadable, or the removal is refused.
int run_remove(RemoveOptions &options)
{
    runner::RemovalOptions &removal_options = options.removal;
    if (options.live)
    {
        options.rootfs = "/";
    }
    (void)runner::resolve_target_mode(options.rootfs, options.live);
    if (options.live && !removal_options.dry_run)
    {
        runner::require_live_privileges(::geteuid());
    }
    std::optional<runner::TargetLock> target_lock;
    if (!removal_options.dry_run)
    {
        target_lock.emplace(options.rootfs);
    }
    removal_options.rootfs_dir = options.rootfs;
    removal_options.log_dir = options.log_dir;
    const runner::InstalledDatabase database = runner::load_installed_database(options.rootfs);
    const runner::RemovalPlan removal =
        runner::plan_package_removal(database, options.packages, removal_options);
    print_removal_plan(removal);

    const runner::RemovalResult removed = runner::execute_package_removal(removal, removal_options);
    std::cout << (removal_options.dry_run ? "Would remove " : "Removed ") << removed.removed.size()
              << " package(s)";
    if (!removal_options.dry_run)
    {
        std::cout << " and " << removed.entries_removed << " filesystem entries";
    }
    std::cout << ".\n";
    if (!removal_options.dry_run && !removed.removed.empty())
    {
        std::cout << "Run ldconfig inside the target system to refresh "
                     "the shared-library cache.\n";
    }
    return 0;
}
} // namespace

Command register_remove_command(CLI::App &app)
{
    auto options = std::make_shared<RemoveOptions>();
    runner::RemovalOptions &removal = options->removal;
    CLI::App *command = app.add_subcommand(
        "remove", "Uninstall packages from a target root filesystem using their file manifests");
    command->add_option("packages", options->packages, "Package node IDs to remove")->required();
    CLI::Option *rootfs_option =
        command->add_option("--rootfs", options->rootfs, "Target root filesystem directory");
    command
        ->add_flag("--live", options->live,
                   "Remove packages from the running system itself (/), as root")
        ->excludes(rootfs_option);
    command->add_option("--logs", options->log_dir,
                        "Build logs directory containing manifests/ and build-state.json");
    command->add_flag("-r,--recursive", removal.recursive,
                      "Also remove installed packages that depend on the given ones");
    command->add_flag("--autoremove", removal.autoremove,
                      "Also remove implicitly installed dependencies that are no longer needed");
    command->add_flag("--force", removal.force,
                      "Ignore reverse dependencies, missing manifests, and base-system guards");
    command->add_flag("--dry-run", removal.dry_run,
                      "Show what would be removed without changing anything");
    return {command, [options] { return run_remove(*options); }};
}

} // namespace alfs::cli
