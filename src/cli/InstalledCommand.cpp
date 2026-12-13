#include "alfs/runner/InstalledDatabase.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <string>

#include "Commands.hpp"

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
};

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

/// @brief Lists the packages recorded in a target's installed database.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the database cannot be read.
int run_installed(const InstalledOptions &options)
{
    runner::InstalledDatabase database = runner::load_installed_database(options.rootfs);
    if (options.explicit_only)
    {
        std::erase_if(database.packages,
                      [](const auto &entry) { return !entry.second.explicit_install; });
    }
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
    auto options = std::make_shared<InstalledOptions>();
    CLI::App *command =
        app.add_subcommand("installed", "List packages recorded in the target system database");
    command->add_option("--rootfs", options->rootfs, "Target root filesystem directory");
    command->add_flag("--json", options->json, "Print the database as raw JSON");
    command->add_flag("--explicit-only", options->explicit_only,
                      "Show only explicitly requested add-on packages");
    return {command, [options] { return run_installed(*options); }};
}

} // namespace alfs::cli
