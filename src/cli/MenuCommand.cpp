#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/tui/ConfigMenu.hpp"

#include <iostream>
#include <memory>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `menu`.
struct MenuOptions
{
    std::string config_path = kDefaultConfigPath;
    bool fetch_books = false;
};

/// @brief Opens the TUI configurator and saves the configuration on request.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the books cannot be loaded or the file cannot be saved.
int run_menu(const MenuOptions &options)
{
    core::DistroConfig config = load_config_if_present(options.config_path);
    if (options.fetch_books)
    {
        parser::BookFetcher::sync_all(config, false);
    }
    const core::PlaceholderRules placeholder_rules =
        load_placeholder_rules(core::locate_rules_file(kDefaultRulesPath));
    // Tracked custom packages without a locked release are shown; `plan` refuses them.
    const auto packages =
        load_configured_packages(config, placeholder_rules, nullptr, CustomLocks::Optional);
    const tui::ConfigMenu::BaseBookLoader load_base =
        [&placeholder_rules](const core::DistroConfig &probe)
    {
        return load_base_book(probe, placeholder_rules);
    };
    const tui::ConfigMenu::BaseBookLoader load_all =
        [&placeholder_rules](const core::DistroConfig &probe)
    {
        // Not printed: the menu owns the terminal while it reloads.
        std::vector<std::string> ignored_warnings;
        return load_configured_packages(probe, placeholder_rules, &ignored_warnings,
                                        CustomLocks::Optional);
    };
    if (tui::ConfigMenu::run(config, packages, placeholder_rules, load_base, options.config_path,
                             load_all))
    {
        config.save_to_file(options.config_path);
        std::cout << "Saved configuration to " << options.config_path << "\n";
    }
    return 0;
}
} // namespace

Command register_menu_command(CLI::App &app)
{
    auto options = std::make_shared<MenuOptions>();
    CLI::App *command = app.add_subcommand("menu", "Interactive TUI package & distro configurator");
    command->add_option("-c,--config", options->config_path, "Path to distro.toml");
    command->add_flag("--fetch-books", options->fetch_books,
                      "Clone missing XML books before opening menu");
    return {.subcommand = command, .run = [options] { return run_menu(*options); }};
}

} // namespace alfs::cli
