#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/runner/EventStream.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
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

/// @brief Warns when a `[[users]]` entry asks for sudo but no sudo package is planned.
/// @param config Configuration with the accounts.
/// @param plan Resolved plan; receives the warning.
/// @throws None.
void warn_missing_sudo(const core::DistroConfig &config, core::BuildPlan &plan)
{
    if (!config.accounts.wants_sudo())
    {
        return;
    }
    const bool planned = std::ranges::any_of(plan.nodes, [](const auto &entry)
                                             { return entry.second.xml_id == "sudo"; });
    if (!planned)
    {
        plan.warnings.emplace_back(
            "[[users]] asks for sudo access, but no sudo package is in the plan; select "
            "blfs:sudo or the sudoers files are written without visudo and stay unused");
    }
}

/// @brief Runs one phase of `plan` framed by `running` and `ok`/`failed` step events.
/// @param id Step identifier.
/// @param label Step label.
/// @param phase Work of the phase; returns the detail of the `ok` event.
/// @throws std::exception Whatever @p phase throws, after the `failed` event.
void run_phase(std::string_view id, std::string_view label,
               const std::function<std::string()> &phase)
{
    runner::EventStream &events = runner::EventStream::process();
    events.step(id, label, "running", "");
    try
    {
        events.step(id, label, "ok", phase());
    }
    catch (const std::exception &error)
    {
        events.step(id, label, "failed", error.what());
        throw;
    }
}

/// @brief Lists the rule files a plan is resolved with, in hashing order.
/// @param options Parsed options.
/// @return Cycle breakers, placeholders, optional-flag rules, and arch rules.
/// @throws None.
std::vector<std::filesystem::path> plan_rule_files(const core::OptionValues &options)
{
    const std::filesystem::path rules = core::locate_rules_file(options.text("rules"));
    const std::string optional_flags = options.text("optional-flags");
    return {rules, rules.parent_path() / "placeholders.toml",
            optional_flags.empty() ? rules.parent_path() / "optional_flags.toml"
                                   : std::filesystem::path(optional_flags),
            rules.parent_path() / "arch_rules.toml"};
}

/// @brief Records the inputs a plan is made from, so the menu can tell when it is stale.
/// @param config Configuration the plan was made from.
/// @param rule_files Rule files the plan was resolved with.
/// @param plan Plan whose book revisions and input hashes are filled.
/// @throws std::runtime_error If git cannot report a revision.
void record_plan_inputs(const core::DistroConfig &config,
                        const std::vector<std::filesystem::path> &rule_files, core::BuildPlan &plan)
{
    plan.book_revisions = parser::BookFetcher::current_revisions(config);
    plan.config_hash = core::plan_config_hash(config);
    plan.distro_hash = core::plan_distro_hash(config);
    plan.custom_hash = core::plan_custom_hash(config);
    plan.rules_hash = core::plan_rules_hash(rule_files);
    plan.rule_files.clear();
    for (const std::filesystem::path &file : rule_files)
    {
        plan.rule_files.push_back(file.string());
    }
}

/// @brief Prints the plan totals and warnings and writes them as a `summary` event.
/// @param plan Saved plan.
/// @param out_dir Plan directory.
/// @throws None.
void report_plan(const core::BuildPlan &plan, const std::string &out_dir)
{
    std::ostringstream estimated_sbu;
    estimated_sbu << std::fixed << std::setprecision(1) << plan.total_estimated_sbu();
    const std::string disk = format_disk_estimate(plan.total_estimated_disk_mb());
    std::cout << "Generated " << out_dir << " with " << plan.execution_order.size()
              << " build steps (estimated " << estimated_sbu.str() << " SBU, " << disk
              << " disk).\n";
    for (const auto &warning : plan.warnings)
    {
        std::cerr << "[WARN] " << warning << "\n";
    }
    runner::EventStream::process().summary(
        "Generated " + out_dir,
        {{"Build steps", std::to_string(plan.execution_order.size())},
         {"Estimated SBU", estimated_sbu.str()},
         {"Disk space", disk},
         {"Warnings", std::to_string(plan.warnings.size())},
         {"Profile", plan.profile}},
        plan.warnings);
}

/// @brief Resolves the configured books into a build-plan directory.
///
/// @details Reports the phases (books, resolve, host setup, write) as `step`
/// events and the totals as a `summary` event.
///
/// @param options Parsed options (see `core::plan_command_spec`).
/// @return Exit code 0.
/// @throws std::runtime_error If loading, resolving, or saving fails.
int run_plan(const core::OptionValues &options)
{
    const core::DistroConfig config = load_distro_config(options.text("config"));
    // Refuses an unknown target CPU, one that does not run target_arch, and `native` with it
    // before any book is read; a host that cannot build it only draws a warning, because the
    // plan may be built elsewhere (build and add refuse it).
    static_cast<void>(configured_optimization_flags(config, TargetCpuCheck::Warn));
    if (options.flag("fetch-books"))
    {
        run_phase("fetch", "Fetch books",
                  [&config]
                  {
                      parser::BookFetcher::sync_all(config, false);
                      resolve_kernel_version(config);
                      return std::string{};
                  });
    }
    require_kernel_lock(config);
    const std::string rules_path = core::require_rules_file(options.text("rules"));
    const core::PlaceholderRules placeholder_rules = load_placeholder_rules(rules_path);
    std::vector<core::PackageNode> packages;
    run_phase("books", "Load books",
              [&]
              {
                  packages = load_configured_packages(config, placeholder_rules);
                  return std::to_string(packages.size()) + " packages";
              });
    core::BuildPlan plan;
    run_phase("resolve", "Resolve dependencies",
              [&]
              {
                  plan = resolve_plan(packages, config, rules_path, options.text("optional-flags"));
                  return std::to_string(plan.execution_order.size()) + " build steps";
              });
    run_phase("host-setup", "Host setup",
              [&]
              {
                  const bool uses_mlfs_base = core::profile_uses_mlfs_base(config.profile);
                  copy_system_settings(config, plan.system);
                  warn_missing_sudo(config, plan);
                  if (const auto warning =
                          core::missing_username_account_warning(config, placeholder_rules))
                  {
                      plan.warnings.push_back(*warning);
                  }
                  attach_host_setup(plan, uses_mlfs_base ? config.mlfs_dir : config.lfs_dir,
                                    uses_mlfs_base, config.init_system);
                  return std::string{};
              });
    const std::string out_dir = options.text("out");
    run_phase("write", "Write plan",
              [&]
              {
                  record_plan_inputs(config, plan_rule_files(options), plan);
                  core::save_build_plan(plan, out_dir);
                  return "written to " + out_dir;
              });
    report_plan(plan, out_dir);
    return 0;
}
} // namespace

Command register_plan_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::plan_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_plan(*options); }};
}

} // namespace alfs::cli
