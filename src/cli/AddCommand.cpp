#include "alfs/core/BookSource.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageRegistration.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `add`.
struct AddOptions
{
    std::vector<std::string> packages;
    std::string config_path = kDefaultConfigPath;
    std::string rules_path = kDefaultRulesPath;
    std::string optional_flags_path;
    std::string log_dir = "./logs";
    runner::BuildOptions build;
    int jobs = 0;
    bool live = false;
    bool no_track_files = false;
    bool skip_tool_check = false;
    bool no_export = false;
    bool reinstall = false;
    bool register_only = false;
    bool register_base = false;
    bool no_deps = false;
    bool assume_yes = false;
    std::string track_method;
    std::string package_format;
    std::string package_dir;

    CLI::Option *cache_dir_option = nullptr;
    CLI::Option *output_option = nullptr;
    CLI::Option *test_level_option = nullptr;
    CLI::Option *track_method_option = nullptr;
    CLI::Option *package_format_option = nullptr;
};

/// @brief Packages of the plan that `add` builds, in execution order.
struct AddSelection
{
    /// @brief Nodes to build.
    std::vector<std::string> to_build;
    /// @brief Subset of @ref to_build that is already installed.
    std::vector<std::string> to_reinstall;
};

/// @brief Resolved plan and target state that `add` works on.
struct AddContext
{
    /// @brief Configuration with the resolver roots and profile filled in.
    core::DistroConfig config;
    /// @brief Target's installed-package database as it was before `add`.
    runner::InstalledDatabase database;
    /// @brief Plan resolved for the target.
    core::BuildPlan plan;
};

/// @brief Appends @p node_id unless @p destination already contains it.
/// @param destination Dependency resolver roots.
/// @param node_id Fully qualified package identifier.
/// @throws None.
void append_unique(std::vector<std::string> &destination, const std::string &node_id)
{
    if (std::find(destination.begin(), destination.end(), node_id) == destination.end())
    {
        destination.push_back(node_id);
    }
}

/// @brief Collects the resolver roots: installed explicit packages plus the requested ones.
///
/// @param database Target's installed-package database.
/// @param requested Package IDs given on the command line.
/// @return Selected package roots without duplicates.
/// @throws std::runtime_error If a requested ID names a base-system node.
std::vector<std::string> collect_roots(const runner::InstalledDatabase &database,
                                       const std::vector<std::string> &requested)
{
    std::vector<std::string> roots;
    for (const auto &[node_id, package] : database.packages)
    {
        if (!package.explicit_install)
        {
            continue;
        }
        if (package.subpackages.empty())
        {
            append_unique(roots, node_id);
            continue;
        }
        for (const std::string &member : package.subpackages)
        {
            append_unique(roots, node_id + core::kGroupMemberSeparator + member);
        }
    }
    for (const std::string &package_id : requested)
    {
        if (package_id.starts_with("lfs:") || package_id.starts_with("mlfs:"))
        {
            throw std::runtime_error(
                "The add subcommand accepts add-on packages, not base-system nodes: " + package_id);
        }
        append_unique(roots, package_id);
    }
    return roots;
}

/// @brief Chooses the resolver profile that matches the target system.
///
/// @details GLFS targets keep the `glfs` profile so shared references (cmake,
/// mesa, ...) keep resolving to the GLFS packages installed there.
///
/// @param roots Selected package roots.
/// @param target_profile Profile the target system was built with.
/// @return `glfs`, `mlfs`, or `lfs`.
/// @throws std::runtime_error If GLFS packages are requested on an LFS target.
std::string choose_resolver_profile(const std::vector<std::string> &roots,
                                    const std::string &target_profile)
{
    const bool glfs_selected = std::any_of(roots.begin(), roots.end(), [](const std::string &id)
                                           { return id.starts_with("glfs:"); });
    const bool target_uses_mlfs = core::profile_uses_mlfs_base(target_profile);
    if (glfs_selected && !target_uses_mlfs)
    {
        throw std::runtime_error("GLFS packages require an existing MLFS-based target system.");
    }
    if (glfs_selected || target_profile == "glfs")
    {
        return "glfs";
    }
    return target_uses_mlfs ? "mlfs" : "lfs";
}

/// @brief Tells whether the target already has everything the plan wants from a node.
///
/// @details A partially installed group still needs building when the plan
/// asks for members (or the whole group) it does not have.
///
/// @param database Target's installed-package database.
/// @param node_id Plan node identifier.
/// @param node Plan node.
/// @return True when the node is fully installed.
/// @throws None.
bool is_fully_installed(const runner::InstalledDatabase &database, const std::string &node_id,
                        const core::PackageNode &node)
{
    const auto installed = database.packages.find(node_id);
    if (installed == database.packages.end())
    {
        return false;
    }
    const auto &have = installed->second.subpackages;
    if (have.empty())
    {
        return true;
    }
    return !node.selected_subpackages.empty() &&
           std::all_of(node.selected_subpackages.begin(), node.selected_subpackages.end(),
                       [&](const std::string &member)
                       { return std::find(have.begin(), have.end(), member) != have.end(); });
}

/// @brief Picks the add-on nodes of the plan that need building.
///
/// @param plan Resolved plan for the target.
/// @param database Target's installed-package database.
/// @param reinstall Whether installed nodes are rebuilt too.
/// @param include_base Whether LFS/MLFS base-system nodes are selected too
///        (only `add --register --base` records them).
/// @return Nodes to build and the installed subset among them.
/// @throws std::out_of_range If the execution order names an unknown node.
AddSelection select_nodes_to_build(const core::BuildPlan &plan,
                                   const runner::InstalledDatabase &database, bool reinstall,
                                   bool include_base = false)
{
    AddSelection selection;
    for (const std::string &node_id : plan.execution_order)
    {
        const core::PackageNode &node = plan.nodes.at(node_id);
        if (!include_base &&
            (node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS))
        {
            continue;
        }
        const bool installed = is_fully_installed(database, node_id, node);
        if (installed && !reinstall)
        {
            continue;
        }
        selection.to_build.push_back(node_id);
        if (installed)
        {
            selection.to_reinstall.push_back(node_id);
        }
    }
    return selection;
}

/// @brief Fills the executor options for an add-on install.
///
/// @param options Parsed options; command-line values take precedence.
/// @param config Distribution configuration.
/// @param to_reinstall Already installed nodes that are rebuilt.
/// @throws std::runtime_error If a configured format or method is invalid.
void configure_build(AddOptions &options, const core::DistroConfig &config,
                     std::vector<std::string> to_reinstall)
{
    runner::BuildOptions &build = options.build;
    build.log_dir = options.log_dir;
    build.jobs = options.jobs > 0 ? options.jobs : config.jobs;
    if (options.test_level_option->count() == 0)
    {
        build.test_level = config.test_level;
    }
    build.run_tests = build.test_level != "none";
    build.del_la_files = config.del_la_files || build.del_la_files;
    build.strip_binaries = config.strip_binaries || build.strip_binaries;
    build.track_files = config.track_files && !options.no_track_files;
    build.tracking_method = runner::parse_tracking_method(
        options.track_method_option->count() > 0 ? options.track_method : config.track_method);
    build.package_format = runner::parse_package_format(options.package_format_option->count() > 0
                                                            ? options.package_format
                                                            : config.package_format);
    build.package_dir = options.package_dir.empty() ? config.package_dir : options.package_dir;
    if (options.cache_dir_option->count() == 0)
    {
        build.cache_dir = config.cache_dir;
    }
    build.source_cache_dir = config.source_cache_dir;
    build.mirrors = config.mirrors;
    build.download_retries = config.download_retries;
    build.download_timeout = config.download_timeout;
    // Command-line --keep-build-tree entries add to the configured ones.
    build.keep_build_trees.insert(build.keep_build_trees.begin(), config.keep_build_trees.begin(),
                                  config.keep_build_trees.end());
    build.resume = true;
    build.save_temp_system = false;
    // run_add() checked require_existing_system(), so the base system is there.
    build.skip_setup = true;
    build.no_export = options.no_export || options.output_option->count() == 0;
    build.explicit_install_packages = options.packages;
    build.reinstall_packages = std::move(to_reinstall);
}

/// @brief Marks the requested packages as explicitly installed in the database.
///
/// @param rootfs Target root filesystem.
/// @param plan Plan whose target metadata is stored with the database.
/// @param requested Package IDs given on the command line.
/// @throws std::runtime_error If the database cannot be read or written.
void mark_explicit_installs(const std::filesystem::path &rootfs, const core::BuildPlan &plan,
                            const std::vector<std::string> &requested)
{
    runner::InstalledDatabase database = runner::load_installed_database(rootfs);
    bool changed = false;
    for (const std::string &requested_id : requested)
    {
        const std::size_t member_separator =
            requested_id.find(core::kGroupMemberSeparator, requested_id.find(':') + 1);
        const std::string package_id = requested_id.substr(0, member_separator);
        const auto package = database.packages.find(package_id);
        if (package != database.packages.end() && !package->second.explicit_install)
        {
            package->second.explicit_install = true;
            changed = true;
        }
    }
    if (!changed)
    {
        return;
    }
    database.distro_name = plan.distro_name;
    database.profile = plan.profile;
    database.target_arch = plan.target_arch;
    database.init_system = plan.init_system;
    runner::save_installed_database(rootfs, database);
}

/// @brief Loads the configuration and target database and resolves the add-on plan.
///
/// @param options Parsed options.
/// @return Configuration, database, and the plan resolved for the target.
/// @throws std::runtime_error If the configuration, database, or plan is unusable.
AddContext resolve_add_plan(const AddOptions &options)
{
    const runner::BuildOptions &build = options.build;
    AddContext context;
    context.config = core::DistroConfig::load_from_file(options.config_path);
    context.database = runner::load_installed_database(build.rootfs_dir);
    core::DistroConfig &config = context.config;
    const std::string target_profile =
        context.database.profile.empty() ? config.profile : context.database.profile;
    if (!core::is_supported_profile(target_profile))
    {
        throw std::runtime_error("Installed database contains unsupported target profile '" +
                                 target_profile + "'.");
    }
    config.selected_packages = collect_roots(context.database, options.packages);
    config.profile = choose_resolver_profile(config.selected_packages, target_profile);

    const bool target_uses_mlfs = core::profile_uses_mlfs_base(target_profile);
    const auto packages =
        load_configured_packages(config, load_placeholder_rules(options.rules_path));
    context.plan = resolve_plan(packages, config, options.rules_path, options.optional_flags_path);
    context.plan.profile = target_profile;
    attach_host_setup(context.plan, target_uses_mlfs ? config.mlfs_dir : config.lfs_dir,
                      target_uses_mlfs, config.init_system);
    config.apply_system_overrides(context.plan.system);
    return context;
}

/// @brief Picks the plan nodes that `add --register` records.
///
/// @param options Parsed options (`--no-deps`, `--base`, `--reinstall`).
/// @param context Resolved plan and target database.
/// @return Node IDs to record, in plan order.
/// @throws std::out_of_range If the execution order names an unknown node.
std::vector<std::string> select_nodes_to_register(const AddOptions &options,
                                                  const AddContext &context)
{
    std::vector<std::string> node_ids =
        select_nodes_to_build(context.plan, context.database, options.reinstall,
                              options.register_base)
            .to_build;
    if (!options.no_deps)
    {
        return node_ids;
    }
    std::erase_if(node_ids,
                  [&](const std::string &node_id)
                  {
                      const core::PackageNode &node = context.plan.nodes.at(node_id);
                      const bool base =
                          node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS;
                      return !(base && options.register_base) &&
                             std::ranges::none_of(options.packages,
                                                  [&](const std::string &requested)
                                                  {
                                                      return requested == node_id ||
                                                             requested.starts_with(
                                                                 node_id +
                                                                 core::kGroupMemberSeparator);
                                                  });
                  });
    return node_ids;
}

/// @brief Asks on the terminal whether the listed packages may be recorded.
///
/// @param count Number of listed packages.
/// @param rootfs Target root filesystem.
/// @return True when the user answered yes.
/// @throws std::runtime_error If standard input is not a terminal.
bool confirm_registration(std::size_t count, const std::filesystem::path &rootfs)
{
    if (::isatty(STDIN_FILENO) == 0)
    {
        throw std::runtime_error("add --register needs a terminal to confirm the list; pass "
                                 "--yes to record it without asking.");
    }
    std::cout << "Record these " << count << " package(s) as installed in "
              << runner::installed_db_path(rootfs).string() << "? [y/N] " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    return answer == "y" || answer == "Y" || answer == "yes";
}

/// @brief Records packages a hand-built target already has, without building them.
///
/// @param options Parsed options.
/// @param context Resolved plan and target database.
/// @return 0 when the packages were recorded or nothing was to do, 1 when declined.
/// @throws std::runtime_error If the database cannot be written or confirmation is impossible.
int run_register(const AddOptions &options, const AddContext &context)
{
    const std::filesystem::path &rootfs = options.build.rootfs_dir;
    const std::vector<runner::RegistrationEntry> entries = runner::plan_package_registration(
        rootfs, context.plan, select_nodes_to_register(options, context), options.packages);
    if (entries.empty())
    {
        std::cout << "Nothing to register: every selected package is already recorded.\n";
        return 0;
    }
    for (const runner::RegistrationEntry &entry : entries)
    {
        std::cout << "[REGISTER] " << entry.node_id << " "
                  << (entry.version.empty() ? "(unknown version)" : entry.version) << " ("
                  << (entry.evidence.empty() ? "book version, not found on the target"
                                             : "found " + entry.evidence.string())
                  << (entry.explicit_install ? ", explicit" : "") << ")\n";
    }
    if (options.build.dry_run)
    {
        return 0;
    }
    if (!options.assume_yes && !confirm_registration(entries.size(), rootfs))
    {
        std::cout << "Nothing recorded.\n";
        return 1;
    }
    runner::register_packages(rootfs, context.plan, entries);
    std::cout << "Recorded " << entries.size() << " package(s) in "
              << runner::installed_db_path(rootfs).string() << ".\n";
    return 0;
}

/// @brief Checks the arguments, the target, and the host before `add` starts.
///
/// @param options Parsed options; the build options receive the target mode.
/// @throws std::runtime_error If the arguments, target, privileges, or host tools are unusable.
void prepare_add_target(AddOptions &options)
{
    runner::BuildOptions &build = options.build;
    if (options.packages.empty() && !(options.register_only && options.register_base))
    {
        throw std::runtime_error("add needs package IDs (only add --register --base works "
                                 "without them).");
    }
    if (options.live)
    {
        build.rootfs_dir = "/";
    }
    build.target_mode = runner::resolve_target_mode(build.rootfs_dir, options.live);
    if (options.live && !build.dry_run && !options.register_only)
    {
        runner::require_live_privileges(::geteuid());
    }
    if (!build.dry_run && !options.skip_tool_check && !options.register_only)
    {
        require_host_tools(options.live);
    }
    if (!runner::require_existing_system(build.rootfs_dir) && !options.register_only)
    {
        std::cerr << "[WARN] " << build.rootfs_dir.string()
                  << " has no alfs-next installed database; base-system "
                     "packages are assumed to be present.\n";
    }
}

/// @brief Installs add-on packages into an existing target system, or only records them.
/// @param options Parsed options.
/// @return 0 when every package was installed (or recorded), otherwise 1.
/// @throws std::runtime_error If the target, configuration, or plan is unusable.
int run_add(AddOptions &options)
{
    prepare_add_target(options);
    std::optional<runner::TargetLock> target_lock;
    if (!options.build.dry_run)
    {
        target_lock.emplace(options.build.rootfs_dir);
    }
    AddContext context = resolve_add_plan(options);
    if (options.register_only)
    {
        return run_register(options, context);
    }
    const runner::BuildOptions &build = options.build;
    core::BuildPlan &plan = context.plan;
    AddSelection selection = select_nodes_to_build(plan, context.database, options.reinstall);
    plan.execution_order = std::move(selection.to_build);
    for (const std::string &node_id : plan.execution_order)
    {
        std::cout << "[ADD] " << node_id << " ("
                  << runner::infer_node_version(plan.nodes.at(node_id)) << ")\n";
    }

    configure_build(options, context.config, std::move(selection.to_reinstall));
    runner::Executor executor(build);
    if (!executor.execute_plan(plan))
    {
        return 1;
    }
    if (!build.dry_run)
    {
        mark_explicit_installs(build.rootfs_dir, plan, options.packages);
    }
    return 0;
}
} // namespace

Command register_add_command(CLI::App &app)
{
    auto options = std::make_shared<AddOptions>();
    runner::BuildOptions &build = options->build;
    CLI::App *command = app.add_subcommand(
        "add", "Install add-on packages into an existing target root filesystem");
    command->add_option("packages", options->packages, "Explicit package node IDs to install");
    command->add_option("-c,--config", options->config_path, "Distribution configuration");
    command->add_option("-r,--rules", options->rules_path, "Cycle breaker TOML rules");
    command->add_option("--optional-flags", options->optional_flags_path,
                        "Optional dependency flags TOML");
    CLI::Option *rootfs_option =
        command->add_option("--rootfs", build.rootfs_dir, "Existing target root filesystem");
    command
        ->add_flag("--live", options->live, "Install into the running system itself (/), as root")
        ->excludes(rootfs_option);
    command->add_option("--logs", options->log_dir, "Build logs and resume checkpoint directory");
    options->cache_dir_option = command->add_option("--cache-dir", build.cache_dir,
                                                    "Optional persistent source archive cache");
    command->add_option("--opt-blacklist", build.opt_blacklist_path,
                        "TOML package list that disables optimization flags");
    options->output_option = command->add_option(
        "--output", build.output_file, "Optional final rootfs archive output (enables export)");
    command->add_option("-j,--jobs", options->jobs, "Parallel package build jobs")
        ->check(CLI::PositiveNumber);
    options->test_level_option = command
                                     ->add_option("--test-level", build.test_level,
                                                  "Package tests to run: none, critical, or all")
                                     ->check(test_level_validator());
    command->add_flag("--del-la-files", build.del_la_files,
                      "Remove obsolete .la files after chroot builds");
    command->add_flag("--strip", build.strip_binaries, "Strip debug symbols after package builds");
    command
        ->add_option("--keep-build-tree", build.keep_build_trees,
                     "Keep this package's build tree under /usr/src (node ID or name; "
                     "repeatable)")
        ->allow_extra_args(false);
    command->add_flag("--no-track-files", options->no_track_files,
                      "Disable installed-file tracking");
    options->track_method_option =
        command
            ->add_option(
                "--track-method", options->track_method,
                "File tracking method: auto (overlay when supported), overlay, or snapshot")
            ->check(track_method_validator());
    command->add_flag("--skip-tool-check", options->skip_tool_check,
                      "Do not check host programs before installing (see 'doctor')");
    options->package_format_option =
        command->add_option("--package-format", options->package_format,
                            "Binary package format (none, tar.zst, deb, pacman)");
    command->add_option("--package-dir", options->package_dir,
                        "Output directory for generated binary packages");
    command->add_flag("--dry-run", build.dry_run,
                      "Print planned package commands without executing");
    command->add_flag("--verbose", build.verbose, "Stream full package command output");
    command->add_flag("--no-export", options->no_export,
                      "Do not regenerate the final rootfs archive");
    command->add_flag("--reinstall", options->reinstall,
                      "Rebuild packages already present in the installed database");
    CLI::Option *register_option = command->add_flag(
        "--register", options->register_only,
        "Only record the packages (and their dependencies) as installed, without building: "
        "for a system built by hand");
    command
        ->add_flag("--base", options->register_base,
                   "With --register, also record the LFS/MLFS base-system packages")
        ->needs(register_option);
    command
        ->add_flag("--no-deps", options->no_deps,
                   "With --register, record only the named packages, not their dependencies")
        ->needs(register_option);
    command->add_flag("-y,--yes", options->assume_yes, "With --register, record without asking")
        ->needs(register_option);
    return {command, [options] { return run_add(*options); }};
}

} // namespace alfs::cli
