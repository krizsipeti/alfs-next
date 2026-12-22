#include "alfs/core/CommandCatalog.hpp"

#include <string>
#include <utility>
#include <vector>

#include "CatalogOptions.hpp"

namespace alfs::core
{

namespace
{
using namespace catalog_detail;

/// @brief Default `--rootfs` of the commands that work on an installed target.
constexpr const char *kTargetRootfs = "/mnt/lfs";

/// @brief Describes the `--rootfs` option of a command that works on an installed target.
/// @return Common Path option.
/// @throws None.
OptionSpec target_rootfs_option()
{
    return path_option("rootfs", '\0', kTargetRootfs, "Target root filesystem directory", false);
}

/// @brief Describes the `--logs` option that locates legacy manifests.
/// @return Advanced Path option.
/// @throws None.
OptionSpec manifest_logs_option()
{
    return path_option("logs", '\0', "./logs", "Build logs directory with legacy manifests/", true);
}

/// @brief Describes the positional option that names installed packages.
/// @param name Option name.
/// @param type `Text` for one package, `List` for several.
/// @param help Help text.
/// @return Required positional option picked from the target's installed database.
/// @throws None.
OptionSpec installed_package_option(std::string name, OptionType type, std::string help)
{
    OptionSpec option;
    option.name = std::move(name);
    option.type = type;
    option.help = std::move(help);
    option.value_name = "NODE";
    option.positional = true;
    option.required = true;
    option.picker = std::string(kInstalledPackagePicker);
    return option;
}

/// @brief Builds the description of `installed`.
/// @return Options of `installed`; the version comparison options need `--upgradable`.
/// @throws None.
CommandSpec make_installed_spec()
{
    OptionSpec plan =
        path_option("plan", 'p', "", "Compare with this build plan's packages only", true);
    plan.needs = {"upgradable"};
    OptionSpec selected =
        flag_option("selected", "Compare only the configured selection and its dependencies", true);
    selected.needs = {"upgradable"};
    selected.excludes = {"plan"};
    OptionSpec config = config_option("Configuration naming the books");
    config.needs = {"upgradable"};
    OptionSpec rules =
        path_option("rules", 'r', "rules/cycle_breakers.toml", "Cycle breaker TOML rules", true);
    rules.needs = {"upgradable"};
    return {
        .name = "installed",
        .summary = "List packages recorded in the target system database",
        .options = {target_rootfs_option(),
                    flag_option("explicit-only", "Show only explicitly requested add-on packages"),
                    flag_option("upgradable", "List packages whose version in the current "
                                              "books (or --plan) is newer"),
                    plan, selected, config, rules,
                    flag_option("json", "Print the database as raw JSON", true)}};
}

/// @brief Builds the description of `files`.
/// @return Options of `files`.
/// @throws None.
CommandSpec make_files_spec()
{
    return {.name = "files",
            .summary = "List installed files recorded for a package",
            .options = {
                installed_package_option("node_id", OptionType::Text, "Package node identifier"),
                target_rootfs_option(), manifest_logs_option(),
                flag_option("json", "Print manifest as JSON", true)}};
}

/// @brief Builds the description of `owner`.
/// @return Options of `owner`.
/// @throws None.
CommandSpec make_owner_spec()
{
    OptionSpec path;
    path.name = "path";
    path.type = OptionType::Text;
    path.help = "In-chroot file or directory path";
    path.value_name = "PATH";
    path.positional = true;
    path.required = true;
    return {.name = "owner",
            .summary = "Find which package manifest owns a rootfs path",
            .options = {path, target_rootfs_option(), manifest_logs_option()}};
}

/// @brief Describes the `--live` flag that targets the running system.
/// @param help Help text.
/// @return Dangerous Flag that cannot be combined with `--rootfs`.
/// @throws None.
OptionSpec live_option(std::string help)
{
    OptionSpec live = flag_option("live", std::move(help));
    live.dangerous = true;
    live.excludes = {"rootfs"};
    return live;
}

/// @brief Builds the description of `remove`.
/// @return Options of `remove`; the menu previews it with `--dry-run` first.
/// @throws None.
CommandSpec make_remove_spec()
{
    OptionSpec recursive =
        flag_option("recursive", "Also remove installed packages that depend on the given ones");
    recursive.short_flag = 'r';
    OptionSpec force = flag_option(
        "force", "Ignore reverse dependencies, missing manifests, and base-system guards");
    force.dangerous = true;
    OptionSpec logs = path_option("logs", '\0', "./logs",
                                  "Build logs directory containing manifests/ and "
                                  "build-state.json",
                                  true);
    return {.name = "remove",
            .summary =
                "Uninstall packages from a target root filesystem using their file manifests",
            .options = {installed_package_option("packages", OptionType::List,
                                                 "Package node IDs to remove"),
                        target_rootfs_option(),
                        live_option("Remove packages from the running system itself (/), as root"),
                        recursive,
                        flag_option("autoremove", "Also remove implicitly installed dependencies "
                                                  "that are no longer needed"),
                        force,
                        flag_option("dry-run", "Show what would be removed without changing "
                                               "anything"),
                        logs},
            .preview_flag = "dry-run",
            .confirm_flag = ""};
}
/// @brief Describes the options of `add` shown before "Advanced options".
/// @return Packages, target, jobs, tests, the two reinstall flags, dry run, strict
///         offline, and the `--register` options.
/// @throws None.
std::vector<OptionSpec> add_common_options()
{
    OptionSpec packages;
    packages.name = "packages";
    packages.type = OptionType::List;
    packages.help = "Explicit package node IDs to install";
    packages.value_name = "NODE";
    packages.positional = true;
    OptionSpec jobs =
        configured_option("jobs", OptionType::Integer, {}, kJobsKey, "Parallel package build jobs");
    jobs.short_flag = 'j';
    OptionSpec base =
        flag_option("base", "With --register, also record the LFS/MLFS base-system packages");
    base.needs = {"register"};
    OptionSpec no_deps = flag_option(
        "no-deps", "With --register, record only the named packages, not their dependencies");
    no_deps.needs = {"register"};
    OptionSpec reinstall_all =
        flag_option("reinstall-all",
                    "Rebuild every installed add-on package of the plan, not only the named ones");
    reinstall_all.excludes = {"reinstall"};
    OptionSpec yes = flag_option("yes", "With --register, record without asking", true);
    yes.short_flag = 'y';
    yes.needs = {"register"};
    return {
        packages,
        target_rootfs_option(),
        live_option("Install into the running system itself (/), as root"),
        jobs,
        configured_option("test-level", OptionType::Choice, {"none", "critical", "all"},
                          kTestLevelKey, "Package tests to run: none, critical, or all"),
        flag_option("reinstall", "Rebuild the named packages even if they are already installed"),
        reinstall_all,
        flag_option("dry-run", "Print planned package commands without executing"),
        flag_option("offline",
                    "Refuse packages that need network access while building, and any fetch "
                    "of a missing source or firmware blob (strict offline)"),
        flag_option("register", "Only record the packages (and their dependencies) as "
                                "installed, without building them"),
        base,
        no_deps,
        yes};
}

/// @brief Describes the advanced options of `add`.
/// @return Configuration, caches, build switches, tracking, packaging, and export options.
/// @throws None.
std::vector<OptionSpec> add_advanced_options()
{
    OptionSpec keep_tree;
    keep_tree.name = "keep-build-tree";
    keep_tree.type = OptionType::List;
    keep_tree.help = "Keep this package's build tree under /usr/src (node ID or name; repeatable)";
    keep_tree.value_name = "NODE";
    std::vector<OptionSpec> options = {
        config_option("Distribution configuration"),
        path_option("rules", 'r', "rules/cycle_breakers.toml", "Cycle breaker TOML rules", true),
        path_option("optional-flags", '\0', "", "Optional dependency flags TOML", true),
        path_option("logs", '\0', "./logs", "Build logs and resume checkpoint directory", true),
        cache_dir_option("Directory caching downloaded source archives (overrides "
                         "[build].cache_dir)"),
        source_cache_dir_option(),
        path_option("opt-blacklist", '\0', "rules/opt_blacklist.toml",
                    "TOML package list that disables optimization flags", true),
        path_option("output", '\0', "", "Optional final rootfs archive output (enables export)",
                    true),
        flag_option("del-la-files", "Remove obsolete .la files after chroot builds"),
        flag_option("strip", "Strip debug symbols after package builds"),
        keep_tree,
        flag_option("no-track-files", "Disable installed-file tracking"),
        configured_option("track-method", OptionType::Choice, {"auto", "overlay", "snapshot"},
                          kTrackMethodKey, "File tracking method: auto, overlay, or snapshot"),
        flag_option("skip-tool-check", "Do not check host programs before installing (see "
                                       "'doctor')"),
        configured_option("package-format", OptionType::Choice,
                          {"none", "tar.zst", "deb", "pacman"}, kPackageFormatKey,
                          "Binary package format (none, tar.zst, deb, pacman)"),
        package_dir_option(),
        flag_option("verbose", "Stream full package command output"),
        flag_option("no-export", "Do not regenerate the final rootfs archive"),
        flag_option("accept-system-config",
                    "Record changed system configuration as reconciled after updating the "
                    "target's /etc by hand")};
    const std::vector<OptionSpec> adaptive = adaptive_jobs_options();
    options.insert(options.end(), adaptive.begin(), adaptive.end());
    const std::vector<OptionSpec> tree = build_tree_options();
    options.insert(options.end(), tree.begin(), tree.end());
    for (OptionSpec &option : options)
    {
        option.advanced = true;
    }
    return options;
}

/// @brief Builds the description of `add`.
/// @return Options of `add`; the menu previews it with `--dry-run` and adds `--yes` to a
///         confirmed `--register`.
/// @throws None.
CommandSpec make_add_spec()
{
    std::vector<OptionSpec> options = add_common_options();
    const std::vector<OptionSpec> advanced = add_advanced_options();
    options.insert(options.end(), advanced.begin(), advanced.end());
    return {.name = "add",
            .summary = "Install add-on packages into an existing target root filesystem",
            .options = std::move(options),
            .preview_flag = "dry-run",
            .confirm_flag = "yes"};
}
} // namespace

const CommandSpec &installed_command_spec()
{
    static const CommandSpec spec = make_installed_spec();
    return spec;
}

const CommandSpec &files_command_spec()
{
    static const CommandSpec spec = make_files_spec();
    return spec;
}

const CommandSpec &owner_command_spec()
{
    static const CommandSpec spec = make_owner_spec();
    return spec;
}

const CommandSpec &add_command_spec()
{
    static const CommandSpec spec = make_add_spec();
    return spec;
}

const CommandSpec &remove_command_spec()
{
    static const CommandSpec spec = make_remove_spec();
    return spec;
}

} // namespace alfs::core
