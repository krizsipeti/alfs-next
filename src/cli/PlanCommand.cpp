#include "alfs/parser/BookFetcher.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `plan`.
struct PlanOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string out_dir = "build-plan";
    std::string rules_path = kDefaultRulesPath;
    std::string optional_flags_path;
    bool fetch_books = false;
};

/// @brief Formats a megabyte estimate using MB or GB display units.
///
/// @param estimate_mb Disk-space estimate in megabytes.
/// @return One-decimal MB or two-decimal GB representation.
/// @throws None.
std::string format_disk_estimate(double estimate_mb)
{
    std::ostringstream output;
    if (estimate_mb >= 1024.0)
    {
        output << std::fixed << std::setprecision(2) << estimate_mb / 1024.0 << " GB";
    }
    else
    {
        output << std::fixed << std::setprecision(1) << estimate_mb << " MB";
    }
    return output.str();
}

/// @brief Copies the configured system settings into a new plan.
///
/// @param config Distribution settings.
/// @param system Plan system settings to fill.
/// @throws None.
void copy_system_settings(const core::DistroConfig &config, core::SystemConfig &system)
{
    system.hostname = config.hostname;
    system.timezone = config.timezone;
    system.locale = config.locale;
    system.keymap = config.keymap;
    system.paper_size = config.paper_size.empty() ? "A4" : config.paper_size;
    system.kernel_config = config.kernel_config;
    system.root_device = config.root_device;
    system.root_fstype = config.root_fstype;
    system.network_mode = config.network_mode;
    system.network_device = config.network_device;
    system.ip_address = config.ip_address;
    system.gateway = config.gateway;
    system.dns_server = config.dns_server;
    system.secondary_dns_server = config.secondary_dns_server;
    system.domain_name = config.domain_name;
    system.console_font = config.console_font;
    system.console_loglevel = config.console_loglevel;
    system.fstab_file = config.fstab_file;
}

/// @brief Records the checked-out commit of every book repository in the plan.
///
/// @param config Distribution settings naming the book checkouts.
/// @param plan Plan whose `book_revisions` are filled.
/// @throws std::runtime_error If git cannot report a revision.
void record_book_revisions(const core::DistroConfig &config, core::BuildPlan &plan)
{
    for (const auto &repo : parser::BookFetcher::default_repos(config))
    {
        if (!std::filesystem::exists(std::filesystem::path(repo.target_dir) / ".git"))
        {
            continue;
        }
        std::string key = repo.name;
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        plan.book_revisions[key] = parser::BookFetcher::current_revision(repo);
    }
}

/// @brief Resolves the configured books into a build-plan directory.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If loading, resolving, or saving fails.
int run_plan(const PlanOptions &options)
{
    const core::DistroConfig config = core::DistroConfig::load_from_file(options.config_path);
    if (options.fetch_books)
    {
        parser::BookFetcher::sync_all(config, false);
    }
    const bool uses_mlfs_base = core::profile_uses_mlfs_base(config.profile);
    const std::string host_book = uses_mlfs_base ? config.mlfs_dir : config.lfs_dir;
    const auto packages =
        load_configured_packages(config, load_placeholder_rules(options.rules_path));
    core::BuildPlan plan =
        resolve_plan(packages, config, options.rules_path, options.optional_flags_path);
    copy_system_settings(config, plan.system);
    attach_host_setup(plan, host_book, uses_mlfs_base, config.init_system);
    record_book_revisions(config, plan);
    core::save_build_plan(plan, options.out_dir);

    std::ostringstream estimated_sbu;
    estimated_sbu << std::fixed << std::setprecision(1) << plan.total_estimated_sbu();
    std::cout << "Generated " << options.out_dir << " with " << plan.execution_order.size()
              << " build steps (estimated " << estimated_sbu.str() << " SBU, "
              << format_disk_estimate(plan.total_estimated_disk_mb()) << " disk).\n";
    for (const auto &warning : plan.warnings)
    {
        std::cerr << "[WARN] " << warning << "\n";
    }
    return 0;
}
} // namespace

Command register_plan_command(CLI::App &app)
{
    auto options = std::make_shared<PlanOptions>();
    CLI::App *command = app.add_subcommand(
        "plan", "Resolve multi-book XML into a content-addressed build-plan directory");
    command->add_option("-c,--config", options->config_path, "Input distro.toml");
    command->add_option("-o,--out", options->out_dir, "Output build-plan directory");
    command->add_option("-r,--rules", options->rules_path, "Cycle breaker TOML rules");
    command->add_option("--optional-flags", options->optional_flags_path,
                        "Optional dependency flags TOML");
    command->add_flag("--fetch-books", options->fetch_books,
                      "Clone missing XML books before resolving plan");
    return {command, [options] { return run_plan(*options); }};
}

} // namespace alfs::cli
