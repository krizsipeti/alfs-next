#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageUpgrades.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `installed`.
struct InstalledOptions
{
    std::filesystem::path rootfs = "/mnt/lfs";
    bool json = false;
    bool explicit_only = false;
    bool upgradable = false;
    bool selected_only = false;
    std::string config_path = kDefaultConfigPath;
    std::string rules_path = kDefaultRulesPath;
    std::string plan_dir;
};

/// @brief Reads the options of `installed` from the parsed spec values.
/// @param values Parsed values of `installed_command_spec()`.
/// @return Options.
/// @throws None.
InstalledOptions installed_options_of(const core::OptionValues &values)
{
    InstalledOptions options;
    options.rootfs = core::normal_path(values.text("rootfs"));
    options.json = values.flag("json");
    options.explicit_only = values.flag("explicit-only");
    options.upgradable = values.flag("upgradable");
    options.selected_only = values.flag("selected");
    options.config_path = values.text("config");
    options.rules_path = core::locate_rules_file(values.text("rules"));
    options.plan_dir = values.text("plan");
    return options;
}

/// @brief Writes the listed packages as a `summary` event, one item per package.
/// @param title Headline.
/// @param items Node ID and description of each package.
/// @param rootfs Target root filesystem.
/// @throws None.
void emit_package_summary(const std::string &title,
                          std::vector<std::pair<std::string, std::string>> items,
                          const std::filesystem::path &rootfs)
{
    items.insert(items.begin(), {"Target", rootfs.string()});
    runner::EventStream::process().summary(title, items, {});
}

/// @brief Prints the installed-package database as an aligned table.
/// @param database Database to print; must not be empty.
/// @throws None.
void print_installed_table(const runner::InstalledDatabase &database)
{
    std::cout << std::left << std::setw(34) << "NODE ID" << std::setw(16) << "VERSION"
              << std::setw(11) << "TYPE" << std::setw(22) << "INSTALLED AT"
              << "NAME\n";
    std::cout << std::string(100, '-') << '\n';
    for (const auto &[node_id, package] : database.packages)
    {
        std::cout << std::left << std::setw(34) << node_id << std::setw(16) << package.version
                  << std::setw(11) << (package.explicit_install ? "explicit" : "dep")
                  << std::setw(22) << package.installed_at << package.name << '\n';
    }
}

/// @brief Loads the package nodes whose versions the installed ones are compared with.
///
/// @details With `--plan` the plan's nodes are used and the check is limited
/// to them; otherwise the configured book checkouts are loaded, and with
/// `--selected` the check is limited to the resolved `[selection]` closure.
///
/// @param options Parsed options.
/// @param limit_to Receives the node IDs to check; left empty to check all.
/// @return Package nodes carrying the current versions.
/// @throws std::runtime_error If the plan, configuration, or books cannot be read.
std::vector<core::PackageNode> load_version_source(const InstalledOptions &options,
                                                   std::set<std::string> &limit_to)
{
    std::vector<core::PackageNode> nodes;
    if (!options.plan_dir.empty())
    {
        const core::BuildPlan plan = core::load_build_plan(options.plan_dir);
        for (const auto &[node_id, node] : plan.nodes)
        {
            nodes.push_back(node);
            limit_to.insert(node_id);
        }
        return nodes;
    }
    const core::DistroConfig config = load_distro_config(options.config_path);
    // Only versions are compared: a tracked custom package without a lock has none yet.
    nodes = load_configured_packages(config, load_placeholder_rules(options.rules_path), nullptr,
                                     CustomLocks::Optional);
    if (options.selected_only)
    {
        const core::BuildPlan plan = resolve_plan(nodes, config, options.rules_path, {});
        limit_to.insert(plan.execution_order.begin(), plan.execution_order.end());
    }
    return nodes;
}

/// @brief Prints the installed packages that the current books have newer versions of.
/// @param options Parsed options.
/// @param database Target's installed-package database.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan, configuration, or books cannot be read.
int print_upgradable(const InstalledOptions &options, const runner::InstalledDatabase &database)
{
    std::set<std::string> limit_to;
    const std::vector<core::PackageNode> nodes = load_version_source(options, limit_to);
    const std::vector<runner::PackageUpgrade> upgrades =
        runner::find_package_upgrades(database, nodes, limit_to);
    std::vector<std::pair<std::string, std::string>> items;
    items.reserve(upgrades.size());
    for (const runner::PackageUpgrade &upgrade : upgrades)
    {
        items.emplace_back(upgrade.node_id,
                           upgrade.installed_version + " -> " + upgrade.book_version);
    }
    emit_package_summary(std::to_string(upgrades.size()) + " upgradable package(s)",
                         std::move(items), options.rootfs);
    if (options.json)
    {
        nlohmann::json entries = nlohmann::json::array();
        for (const runner::PackageUpgrade &upgrade : upgrades)
        {
            entries.push_back({{"node_id", upgrade.node_id},
                               {"name", upgrade.name},
                               {"installed_version", upgrade.installed_version},
                               {"book_version", upgrade.book_version}});
        }
        std::cout << entries.dump(2) << '\n';
        return 0;
    }
    if (upgrades.empty())
    {
        std::cout << "No upgradable packages: every compared package matches the book.\n";
        return 0;
    }
    std::cout << std::left << std::setw(34) << "NODE ID" << std::setw(16) << "INSTALLED"
              << std::setw(16) << "BOOK" << "NAME\n";
    std::cout << std::string(90, '-') << '\n';
    for (const runner::PackageUpgrade &upgrade : upgrades)
    {
        std::cout << std::left << std::setw(34) << upgrade.node_id << std::setw(16)
                  << upgrade.installed_version << std::setw(16) << upgrade.book_version
                  << upgrade.name << '\n';
    }
    std::cout << upgrades.size() << " package(s) can be upgraded.\n";
    return 0;
}

/// @brief Lists the packages recorded in a target's installed database.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the database, plan, configuration, or books cannot be read.
int run_installed(const InstalledOptions &options)
{
    runner::InstalledDatabase database = runner::load_installed_database(options.rootfs);
    if (options.explicit_only)
    {
        std::erase_if(database.packages,
                      [](const auto &entry) { return !entry.second.explicit_install; });
    }
    if (options.upgradable)
    {
        return print_upgradable(options, database);
    }
    std::vector<std::pair<std::string, std::string>> items;
    items.reserve(database.packages.size());
    for (const auto &[node_id, package] : database.packages)
    {
        items.emplace_back(node_id, package.version +
                                        (package.explicit_install ? ", explicit" : ", dependency"));
    }
    emit_package_summary(std::to_string(database.packages.size()) + " installed package(s)",
                         std::move(items), options.rootfs);
    if (options.json)
    {
        std::cout << nlohmann::json(database).dump(2) << '\n';
    }
    else if (database.packages.empty())
    {
        std::cout << "No installed packages are recorded for " << options.rootfs << ".\n";
    }
    else
    {
        print_installed_table(database);
    }
    return 0;
}
} // namespace

Command register_installed_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::installed_command_spec(), values);
    return {.subcommand = command,
            .run = [values] { return run_installed(installed_options_of(*values)); }};
}

} // namespace alfs::cli
