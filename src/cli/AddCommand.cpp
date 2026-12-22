#include "alfs/core/BookSource.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageRegistration.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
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
#include "SpecOptions.hpp"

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
    /// @brief `--reinstall`: rebuild the named packages even when they are installed.
    bool reinstall = false;
    /// @brief `--reinstall-all`: rebuild every installed add-on package of the plan.
    bool reinstall_all = false;
    bool register_only = false;
    bool register_base = false;
    bool no_deps = false;
    bool assume_yes = false;
    std::string track_method;
    std::string package_format;
    std::string package_dir;

    /// @brief Whether `--memory-reserve` was given; otherwise `[build].memory_reserve_mb` is used.
    bool memory_reserve_given = false;
    /// @brief `--build-tree`, or empty for `[build].build_tree_placement`.
    std::string build_tree;
    /// @brief `--build-tree-dir`, or empty for `[build].build_tree_dir`.
    std::string build_tree_dir;
    /// @brief Whether `--cache-dir` was given; otherwise the configured cache is used.
    bool cache_dir_given = false;
    /// @brief Whether `--source-cache-dir` was given; otherwise `[build].source_cache_dir` is
    ///        used.
    bool source_cache_dir_given = false;
    /// @brief Whether `--output` was given; only then is the rootfs archive exported.
    bool output_given = false;
};

/// @brief Reads the options of `add` from the parsed spec values.
///
/// @details `--test-level`, `--track-method`, and `--package-format` stay empty
/// when not given, so `configure_build` falls back to `distro.toml`.
///
/// @param values Parsed values of `add_command_spec()`.
/// @return Options.
/// @throws None.
AddOptions add_options_of(const core::OptionValues &values)
{
    AddOptions options;
    runner::BuildOptions &build = options.build;
    options.packages = values.list("packages");
    options.config_path = values.text("config");
    options.rules_path = core::require_rules_file(values.text("rules"));
    options.optional_flags_path = values.text("optional-flags");
    build.rootfs_dir = core::normal_path(values.text("rootfs"));
    options.live = values.flag("live");
    options.log_dir = values.text("logs");
    build.cache_dir = values.text("cache-dir");
    options.cache_dir_given = values.given("cache-dir");
    build.source_cache_dir = values.text("source-cache-dir");
    build.accept_system_config = values.flag("accept-system-config");
    options.source_cache_dir_given = values.given("source-cache-dir");
    build.opt_blacklist_path = core::locate_rules_file(values.text("opt-blacklist"));
    options.output_given = values.given("output");
    if (options.output_given)
    {
        build.output_file = values.text("output");
    }
    options.jobs = values.integer("jobs", 0);
    build.test_level = values.text("test-level");
    build.del_la_files = values.flag("del-la-files");
    build.adaptive_jobs = values.flag("adaptive-jobs");
    options.memory_reserve_given = values.given("memory-reserve");
    build.memory_reserve_mb = values.integer("memory-reserve", 2048);
    options.build_tree = values.text("build-tree");
    options.build_tree_dir = values.text("build-tree-dir");
    build.strip_binaries = values.flag("strip");
    build.keep_build_trees = values.list("keep-build-tree");
    options.no_track_files = values.flag("no-track-files");
    options.track_method = values.text("track-method");
    options.skip_tool_check = values.flag("skip-tool-check");
    options.package_format = values.text("package-format");
    options.package_dir = values.text("package-dir");
    build.dry_run = values.flag("dry-run");
    build.offline = values.flag("offline");
    build.verbose = values.flag("verbose");
    options.no_export = values.flag("no-export");
    options.reinstall = values.flag("reinstall");
    options.reinstall_all = values.flag("reinstall-all");
    options.register_only = values.flag("register");
    options.register_base = values.flag("base");
    options.no_deps = values.flag("no-deps");
    options.assume_yes = values.flag("yes");
    return options;
}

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
    if (std::ranges::find(destination, node_id) == destination.end())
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
            append_unique(roots,
                          std::format("{}{}{}", node_id, core::kGroupMemberSeparator, member));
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
    const bool glfs_selected =
        std::ranges::any_of(roots, [](const std::string &id) { return id.starts_with("glfs:"); });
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
           std::ranges::all_of(node.selected_subpackages, [&](const std::string &member)
                               { return std::ranges::find(have, member) != have.end(); });
}

/// @brief Tells whether a plan node is one of the packages named on the command line.
///
/// @param node_id Plan node, possibly a group member (`blfs:group/member`).
/// @param named Package IDs given to `add`.
/// @return True for a named package or a member of a named group.
/// @throws None.
bool is_named_package(const std::string &node_id, const std::vector<std::string> &named)
{
    return std::ranges::any_of(
        named,
        [&node_id](const std::string &package_id)
        {
            return node_id == package_id ||
                   (node_id.size() > package_id.size() && node_id.starts_with(package_id) &&
                    node_id[package_id.size()] == core::kGroupMemberSeparator);
        });
}

/// @brief Picks the add-on nodes of the plan that need building.
///
/// @details A node that is not installed yet is always picked. An installed
/// one is picked with `--reinstall-all`, and with `--reinstall` only when it
/// is one of the named packages: their installed dependencies and the other
/// add-ons of the target are left as they are.
///
/// @param plan Resolved plan for the target.
/// @param database Target's installed-package database.
/// @param options Parsed options (`--reinstall`, `--reinstall-all`, the named packages).
/// @param include_base Whether LFS/MLFS base-system nodes are selected too
///        (only `add --register --base` records them).
/// @return Nodes to build and the installed subset among them.
/// @throws std::out_of_range If the execution order names an unknown node.
AddSelection select_nodes_to_build(const core::BuildPlan &plan,
                                   const runner::InstalledDatabase &database,
                                   const AddOptions &options, bool include_base = false)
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
        const bool rebuild = options.reinstall_all ||
                             (options.reinstall && is_named_package(node_id, options.packages));
        if (installed && !rebuild)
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
    if (build.test_level.empty())
    {
        build.test_level = config.test_level;
    }
    build.run_tests = build.test_level != "none";
    build.del_la_files = config.del_la_files || build.del_la_files;
    build.adaptive_jobs = config.adaptive_jobs || build.adaptive_jobs;
    if (!options.memory_reserve_given)
        build.memory_reserve_mb = config.memory_reserve_mb;
    apply_build_tree_placement(options.build_tree, options.build_tree_dir, config, build);
    build.strip_binaries = config.strip_binaries || build.strip_binaries;
    build.track_files = config.track_files && !options.no_track_files;
    build.tracking_method = runner::parse_tracking_method(
        options.track_method.empty() ? config.track_method : options.track_method);
    build.package_format = runner::parse_package_format(
        options.package_format.empty() ? config.package_format : options.package_format);
    build.package_dir = options.package_dir.empty() ? config.package_dir : options.package_dir;
    if (!options.cache_dir_given)
    {
        build.cache_dir = config.cache_dir;
    }
    if (!options.source_cache_dir_given)
    {
        build.source_cache_dir = config.source_cache_dir;
    }
    build.mirrors = config.mirrors;
    build.firmware = config.firmware;
    // Like build: [build] optimize_preset and its flags are part of every
    // node hash, so a later build --resume does not rebuild these packages.
    // A dry run and --register compile nothing, so they need no host that builds the CPU.
    const auto optimization = configured_optimization_flags(
        config,
        build.dry_run || options.register_only ? TargetCpuCheck::None : TargetCpuCheck::Host);
    build.cflags = optimization.cflags;
    build.cxxflags = optimization.cxxflags;
    build.ldflags = optimization.ldflags;
    build.rustflags = optimization.rustflags;
    build.download_retries = config.download_retries;
    build.download_timeout = config.download_timeout;
    // Command-line --keep-build-tree entries add to the configured ones.
    build.keep_build_trees.insert(build.keep_build_trees.begin(), config.keep_build_trees.begin(),
                                  config.keep_build_trees.end());
    build.resume = true;
    build.save_temp_system = false;
    // run_add() checked require_existing_system(), so the base system is there.
    build.skip_setup = true;
    build.no_export = options.no_export || !options.output_given;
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
    context.config = load_distro_config(options.config_path);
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
/// @param options Parsed options (`--no-deps`, `--base`, `--reinstall`, `--reinstall-all`).
/// @param context Resolved plan and target database.
/// @return Node IDs to record, in plan order.
/// @throws std::out_of_range If the execution order names an unknown node.
std::vector<std::string> select_nodes_to_register(const AddOptions &options,
                                                  const AddContext &context)
{
    std::vector<std::string> node_ids =
        select_nodes_to_build(context.plan, context.database, options, options.register_base)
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

/// @brief Writes the packages `add --register` records (or would record) as a `summary` event.
/// @param entries Packages to record.
/// @param rootfs Target root filesystem.
/// @param recorded Whether they were written to the database.
/// @throws None.
void emit_register_summary(const std::vector<runner::RegistrationEntry> &entries,
                           const std::filesystem::path &rootfs, bool recorded)
{
    std::vector<std::pair<std::string, std::string>> items = {{"Target", rootfs.string()}};
    for (const runner::RegistrationEntry &entry : entries)
    {
        items.emplace_back(entry.node_id,
                           entry.version.empty() ? "unknown version" : entry.version);
    }
    runner::EventStream::process().summary(
        std::to_string(entries.size()) +
            (recorded ? " package(s) recorded as installed" : " package(s) to record as installed"),
        items, {});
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
        emit_register_summary(entries, rootfs, false);
        return 0;
    }
    if (!options.assume_yes && !confirm_registration(entries.size(), rootfs))
    {
        std::cout << "Nothing recorded.\n";
        return 1;
    }
    runner::register_packages(rootfs, context.plan, entries);
    emit_register_summary(entries, rootfs, true);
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

/// @brief Writes the packages `add` built (or would build) as a `summary` event.
/// @param plan Plan whose execution order holds the packages.
/// @param build Build options: target and dry run.
/// @param succeeded Whether every package was built.
/// @throws std::out_of_range If the plan is inconsistent.
void emit_add_summary(const core::BuildPlan &plan, const runner::BuildOptions &build,
                      bool succeeded)
{
    std::vector<std::pair<std::string, std::string>> items = {
        {"Target", build.rootfs_dir.string()}};
    for (const std::string &node_id : plan.execution_order)
    {
        items.emplace_back(node_id, runner::infer_node_version(plan.nodes.at(node_id)));
    }
    std::string title = std::to_string(plan.execution_order.size()) + " package(s) ";
    if (build.dry_run)
    {
        title += "to install";
    }
    else
    {
        title += succeeded ? "installed" : "to install; the build failed";
    }
    runner::EventStream::process().summary(title, items, {});
}

/// @brief Installs add-on packages into an existing target system, or only records them.
/// @param options Parsed options.
/// @return 0 when every package was installed (or recorded), otherwise 1.
/// @throws std::runtime_error If the target, configuration, or plan is unusable.
int run_add(AddOptions &options)
{
    if (options.reinstall && options.packages.empty())
    {
        throw std::runtime_error("--reinstall rebuilds the packages named on the command line; "
                                 "name them, or use --reinstall-all to rebuild every add-on");
    }
    prepare_add_target(options);
    std::optional<runner::TargetLock> target_lock;
    if (!options.build.dry_run)
    {
        target_lock.emplace(options.build.rootfs_dir);
        (void)runner::recover_pending_package_removal(options.build.rootfs_dir, options.log_dir);
    }
    AddContext context = resolve_add_plan(options);
    if (options.register_only)
    {
        return run_register(options, context);
    }
    const runner::BuildOptions &build = options.build;
    core::BuildPlan &plan = context.plan;
    if (!build.dry_run)
    {
        require_host_builds_arch(plan.target_arch, options.live, !options.skip_tool_check);
    }
    AddSelection selection = select_nodes_to_build(plan, context.database, options);
    plan.execution_order = std::move(selection.to_build);
    for (const std::string &node_id : plan.execution_order)
    {
        std::cout << "[ADD] " << node_id << " ("
                  << runner::infer_node_version(plan.nodes.at(node_id)) << ")\n";
    }

    configure_build(options, context.config, std::move(selection.to_reinstall));
    if (!build.dry_run)
    {
        // Ctrl+C and SIGUSR1 stop add as they stop build: between or inside
        // packages, with a checkpoint.
        runner::install_build_signal_handlers();
    }
    runner::Executor executor(build);
    const bool succeeded = executor.execute_plan(plan);
    emit_add_summary(plan, build, succeeded);
    if (!succeeded)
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
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::add_command_spec(), values);
    return {.subcommand = command,
            .run = [values]
            {
                AddOptions options = add_options_of(*values);
                return run_add(options);
            }};
}

} // namespace alfs::cli
