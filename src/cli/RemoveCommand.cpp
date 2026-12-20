#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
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
/// @brief Parsed options of `remove`.
struct RemoveOptions
{
    std::vector<std::string> packages;
    std::filesystem::path rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
    bool live = false;
    runner::RemovalOptions removal;
};

/// @brief Reads the options of `remove` from the parsed spec values.
/// @param values Parsed values of `remove_command_spec()`.
/// @return Options.
/// @throws None.
RemoveOptions remove_options_of(const core::OptionValues &values)
{
    RemoveOptions options;
    options.packages = values.list("packages");
    options.rootfs = core::normal_path(values.text("rootfs"));
    options.log_dir = values.text("logs");
    options.live = values.flag("live");
    options.removal.recursive = values.flag("recursive");
    options.removal.autoremove = values.flag("autoremove");
    options.removal.force = values.flag("force");
    options.removal.dry_run = values.flag("dry-run");
    return options;
}

/// @brief Joins node IDs with commas.
/// @param nodes Node IDs.
/// @return The list, or `-` when empty.
/// @throws None.
std::string joined_nodes(const std::vector<std::string> &nodes)
{
    std::string text;
    for (const std::string &node : nodes)
    {
        text += (text.empty() ? "" : ", ") + node;
    }
    return text.empty() ? "-" : text;
}

/// @brief Writes a removal as a `summary` event: the menu shows it before asking to remove.
/// @param removal Planned removal.
/// @param removed Result of the removal (what a dry run would remove).
/// @param options Parsed options.
/// @throws None.
void emit_removal_summary(const runner::RemovalPlan &removal, const runner::RemovalResult &removed,
                          const RemoveOptions &options)
{
    const bool dry_run = options.removal.dry_run;
    std::vector<std::pair<std::string, std::string>> items = {
        {"Target", options.rootfs.string()},
        {"Packages", joined_nodes(removal.packages)},
        {"Dependents", joined_nodes(removal.cascaded)},
        {"Orphans", joined_nodes(removal.orphans)},
        {dry_run ? "Would remove" : "Removed",
         std::to_string(removed.removed.size()) + " package(s)"}};
    if (!dry_run)
    {
        items.emplace_back("Filesystem entries", std::to_string(removed.entries_removed));
    }
    std::vector<std::string> warnings = removal.warnings;
    for (const auto &[target, dependents] : removal.blockers)
    {
        warnings.push_back("--force: " + target + " is still needed by " +
                           joined_nodes(dependents));
    }
    runner::EventStream::process().summary(dry_run ? "Removal preview" : "Removed packages", items,
                                           warnings);
}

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
    std::optional<std::string> recovered;
    if (!removal_options.dry_run)
    {
        recovered = runner::recover_pending_package_removal(options.rootfs, options.log_dir);
    }
    std::vector<std::string> requested = options.packages;
    if (recovered)
    {
        std::erase(requested, *recovered);
    }

    const runner::InstalledDatabase database = runner::load_installed_database(options.rootfs);
    runner::RemovalPlan removal;
    if (!requested.empty() || !recovered)
    {
        removal = runner::plan_package_removal(database, requested, removal_options);
    }
    print_removal_plan(removal);

    runner::RemovalPlan summary_removal = removal;
    runner::RemovalResult removed;
    if (recovered)
    {
        std::cout << "[REMOVE] " << *recovered << " (pending removal recovered)\n";
        removed.removed.push_back(*recovered);
        summary_removal.packages.insert(summary_removal.packages.begin(), *recovered);
    }
    if (!removal.packages.empty())
    {
        const runner::RemovalResult remaining =
            runner::execute_package_removal(removal, removal_options);
        removed.entries_removed = remaining.entries_removed;
        for (const std::string &node_id : remaining.removed)
        {
            removed.removed.push_back(node_id);
        }
    }
    emit_removal_summary(summary_removal, removed, options);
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
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::remove_command_spec(), values);
    return {.subcommand = command,
            .run = [values]
            {
                RemoveOptions options = remove_options_of(*values);
                return run_remove(options);
            }};
}

} // namespace alfs::cli
