#include "alfs/core/CommandCatalog.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CatalogOptions.hpp"

namespace alfs::core
{

namespace catalog_detail
{
OptionSpec config_option(std::string help)
{
    OptionSpec option;
    option.name = "config";
    option.short_flag = 'c';
    option.type = OptionType::Path;
    option.default_value = "distro.toml";
    option.help = std::move(help);
    option.value_name = "PATH";
    option.config_key = std::string(kConfigFileKey);
    option.advanced = true;
    return option;
}

OptionSpec flag_option(std::string name, std::string help, bool advanced)
{
    OptionSpec option;
    option.name = std::move(name);
    option.type = OptionType::Flag;
    option.help = std::move(help);
    option.advanced = advanced;
    return option;
}

OptionSpec path_option(std::string name, char short_flag, std::string default_value,
                       std::string help, bool advanced)
{
    OptionSpec option;
    option.name = std::move(name);
    option.short_flag = short_flag;
    option.type = OptionType::Path;
    option.default_value = std::move(default_value);
    option.help = std::move(help);
    option.value_name = "PATH";
    option.advanced = advanced;
    return option;
}

OptionSpec configured_option(std::string name, OptionType type, std::vector<std::string> choices,
                             std::string_view config_key, std::string help)
{
    OptionSpec option;
    option.name = std::move(name);
    option.type = type;
    option.choices = std::move(choices);
    option.config_key = std::string(config_key);
    option.help = std::move(help);
    option.value_name = type == OptionType::Integer ? "N" : "VALUE";
    return option;
}
OptionSpec package_dir_option()
{
    OptionSpec option = path_option("package-dir", '\0', "",
                                    "Output directory for generated binary packages", true);
    option.config_key = std::string(kPackageDirKey);
    return option;
}

OptionSpec source_cache_dir_option()
{
    OptionSpec option =
        configured_option("source-cache-dir", OptionType::Path, {}, kSourceCacheKey,
                          "Host directory of prefetched sources checked before downloading "
                          "(overrides [build].source_cache_dir)");
    option.value_name = "PATH";
    option.advanced = true;
    return option;
}

std::vector<OptionSpec> adaptive_jobs_options()
{
    OptionSpec reserve;
    reserve.name = "memory-reserve";
    reserve.type = OptionType::Integer;
    reserve.help = "MiB kept free while --adaptive-jobs chooses (overrides "
                   "[build].memory_reserve_mb, default 2048)";
    reserve.value_name = "MB";
    reserve.advanced = true;
    reserve.config_key = std::string(kMemoryReserveKey);
    OptionSpec adaptive = flag_option("adaptive-jobs",
                                      "Lower each package's job count so its compiler jobs fit "
                                      "in memory (--jobs is the upper limit)",
                                      true);
    adaptive.config_key = std::string(kAdaptiveJobsKey);
    return {adaptive, reserve};
}

std::vector<OptionSpec> build_tree_options()
{
    OptionSpec placement;
    placement.name = "build-tree";
    placement.type = OptionType::Choice;
    placement.choices = {"sources", "auto", "ram", "disk"};
    placement.help =
        "Where package trees are built: sources, auto (RAM when it fits, else the "
        "fast disk when faster), ram, or disk (overrides [build].build_tree_placement)";
    placement.value_name = "MODE";
    placement.advanced = true;
    placement.config_key = std::string(kBuildTreeKey);
    OptionSpec directory = path_option("build-tree-dir", '\0', "",
                                       "Fast disk directory for --build-tree disk/auto (overrides "
                                       "[build].build_tree_dir)",
                                       true);
    directory.config_key = std::string(kBuildTreeDirKey);
    return {placement, directory};
}

OptionSpec cache_dir_option(std::string help)
{
    OptionSpec option = path_option("cache-dir", '\0', "", std::move(help), true);
    option.config_key = std::string(kCacheDirKey);
    return option;
}
} // namespace catalog_detail

namespace
{
using namespace catalog_detail;

/// @brief Returns an `[image]` setting as option text.
/// @param setting Setting name after `image.`.
/// @param config Loaded configuration.
/// @return The value, or nothing for an unknown setting.
/// @throws None.
std::optional<std::string> image_setting(const std::string &setting, const DistroConfig &config)
{
    if (setting == "output")
    {
        return config.image_output;
    }
    if (setting == "format")
    {
        return config.image_format;
    }
    if (setting == "boot_mode")
    {
        return config.image_boot_mode;
    }
    if (setting == "size")
    {
        return config.image_size;
    }
    if (setting == "esp_size_mb")
    {
        return std::to_string(config.image_esp_size_mb);
    }
    if (setting == "kernel_cmdline")
    {
        return config.image_kernel_cmdline;
    }
    return std::nullopt;
}

/// @brief Returns a `[build]` setting used by `prefetch`, `pack`, `build`, and `add` as option
///        text.
/// @param key `kSourceCacheKey`, `kPackageFormatKey`, `kPackageDirKey`, or `kTrackMethodKey`.
/// @param config Loaded configuration.
/// @return The value; nothing for an unknown key, an empty cache, or the format `none`.
/// @throws None.
std::optional<std::string> build_setting(const std::string &key, const DistroConfig &config)
{
    if (key == kSourceCacheKey && !config.source_cache_dir.empty())
    {
        return config.source_cache_dir;
    }
    if (key == kPackageFormatKey && config.package_format != "none")
    {
        return config.package_format;
    }
    if (key == kPackageDirKey)
    {
        return config.package_dir;
    }
    if (key == kTrackMethodKey)
    {
        return config.track_method;
    }
    if (key == kCacheDirKey && !config.cache_dir.empty())
    {
        return config.cache_dir;
    }
    if (key == kAdaptiveJobsKey && config.adaptive_jobs)
    {
        return std::string("true");
    }
    if (key == kMemoryReserveKey)
    {
        return std::to_string(config.memory_reserve_mb);
    }
    if (key == kBuildTreeKey)
    {
        return config.build_tree_placement;
    }
    if (key == kBuildTreeDirKey && !config.build_tree_dir.empty())
    {
        return config.build_tree_dir;
    }
    return std::nullopt;
}

/// @brief Builds the description of `doctor`.
/// @return Options of `doctor`.
/// @throws None.
CommandSpec make_doctor_spec()
{
    OptionSpec feature;
    feature.name = "feature";
    feature.type = OptionType::List;
    feature.default_value = "core,overlay,fetch";
    feature.choices = {"core", "overlay", "fetch", "image", "live", "ia32"};
    feature.help = "Feature to check";
    feature.value_name = "FEATURE";
    OptionSpec path;
    path.name = "path";
    path.type = OptionType::List;
    path.default_value = "/mnt/lfs";
    path.help = "Directory to examine for building: target root, sources, cache (repeatable)";
    path.value_name = "DIR";
    return {
        .name = "doctor",
        .summary = "Check the host programs, versions, kernel features, and hardware alfs-next "
                   "uses",
        .options = {
            feature, path, flag_option("all", "Check every feature"),
            flag_option("live",
                        "Check for live mode (running system, root) instead of rootless builds"),
            flag_option("no-probe", "Only look for programs; do not start test sandboxes", true),
            flag_option("benchmark",
                        "Measure how fast each --path and /dev/shm take build writes "
                        "(32 MiB and 256 small files each)",
                        true)}};
}

/// @brief Builds the description of `fetch`.
/// @return Options of `fetch`.
/// @throws None.
CommandSpec make_fetch_spec()
{
    OptionSpec update = flag_option("update", "Pull latest commits if repositories already exist");
    update.short_flag = 'u';
    return {.name = "fetch",
            .summary = "Clone or update LFS/MLFS/BLFS/GLFS/SLFS XML book repositories",
            .options = {config_option("Path to distro.toml"), update}};
}

/// @brief Builds the description of `check`.
/// @return Options of `check`.
/// @throws None.
CommandSpec make_check_spec()
{
    OptionSpec book;
    book.name = "book";
    book.type = OptionType::Choice;
    book.choices = {"lfs", "mlfs"};
    book.help = "Book to check";
    book.value_name = "BOOK";
    book.config_key = std::string(kBaseBookKey);
    book.required = true;
    return {.name = "check",
            .summary = "Run only the LFS or MLFS host requirements script",
            .options = {book, config_option("Configuration containing the book directory")}};
}

/// @brief Builds the description of `plan`.
/// @return Options of `plan`.
/// @throws None.
CommandSpec make_plan_spec()
{
    OptionSpec config = config_option("Input distro.toml");
    return {.name = "plan",
            .summary = "Resolve multi-book XML into a content-addressed build-plan directory",
            .options = {
                path_option("out", 'o', std::string(kDefaultPlanDirectory),
                            "Output build-plan directory", false),
                config,
                path_option("rules", 'r', "rules/cycle_breakers.toml",
                            "Cycle breaker TOML rules (placeholders.toml and "
                            "optional_flags.toml are read next to it)",
                            true),
                path_option("optional-flags", '\0', "",
                            "Optional dependency flags TOML (default: optional_flags.toml "
                            "next to the cycle breaker rules)",
                            true),
                flag_option("fetch-books", "Clone missing XML books before resolving plan", true)}};
}

/// @brief Describes the common options of `build`: plan, target, jobs, tests, resume,
///        breakpoint, and strict offline.
/// @return Options shown first in the menu.
/// @throws None.
std::vector<OptionSpec> build_common_options()
{
    OptionSpec jobs = configured_option("jobs", OptionType::Integer, {}, kJobsKey,
                                        "Parallel build jobs (overrides config)");
    jobs.short_flag = 'j';
    OptionSpec break_at;
    break_at.name = "break-at";
    break_at.type = OptionType::Text;
    break_at.help = "Stop before this package node; resume later with --resume";
    break_at.value_name = "NODE";
    break_at.picker = std::string(kPlanNodePicker);
    return {path_option("plan", 'p', std::string(kDefaultPlanDirectory),
                        "Input build-plan directory", false),
            path_option("rootfs", '\0', "/mnt/lfs", "Target LFS rootfs directory", false),
            jobs,
            configured_option("test-level", OptionType::Choice, {"none", "critical", "all"},
                              kTestLevelKey, "Package tests to run: none, critical, or all"),
            flag_option("resume", "Resume from completed build nodes in logs/build-state.json"),
            break_at,
            flag_option("offline",
                        "Refuse a plan whose packages need network access while building, "
                        "and any fetch of a missing source or firmware blob (strict offline)"),
            flag_option("verbose", "Stream full build command output to the terminal")};
}

/// @brief Builds the description of `build`.
/// @return Options of `build`; everything after the common ones is advanced.
/// @throws None.
CommandSpec make_build_spec()
{
    std::vector<OptionSpec> options = build_common_options();
    OptionSpec keep_tree;
    keep_tree.name = "keep-build-tree";
    keep_tree.type = OptionType::List;
    keep_tree.help = "Keep this package's build tree under /usr/src (node ID or name; repeatable)";
    keep_tree.value_name = "NODE";
    keep_tree.advanced = true;
    const OptionSpec track_method = configured_option(
        "track-method", OptionType::Choice, {"auto", "overlay", "snapshot"}, kTrackMethodKey,
        "File tracking method: auto (overlay when supported), overlay, or snapshot");
    const OptionSpec package_format = configured_option(
        "package-format", OptionType::Choice, {"none", "tar.zst", "deb", "pacman"},
        kPackageFormatKey, "Binary package format (none, tar.zst, deb, pacman)");
    OptionSpec accept_system_config = flag_option(
        "accept-system-config",
        "With --resume: record changed system configuration as reconciled after updating the "
        "target's /etc by hand",
        true);
    accept_system_config.needs = {"resume"};
    std::vector<OptionSpec> advanced = {
        config_option("Optional build configuration for default options"),
        cache_dir_option("Directory caching downloaded source archives (overrides "
                         "[build].cache_dir)"),
        source_cache_dir_option(),
        path_option("opt-blacklist", '\0', "rules/opt_blacklist.toml",
                    "TOML package list that disables optimization flags", true),
        path_option("output", '\0', "./alfs-rootfs.tar.zst", "Output rootfs archive (.tar.zst)",
                    true),
        flag_option("tests", "Shorthand for --test-level all", true),
        flag_option("del-la-files",
                    "Delete obsolete .la files after successful chroot package builds", true),
        flag_option("strip", "Strip debug symbols from binaries and libraries after the build",
                    true),
        flag_option("save-temp-system",
                    "Save a temporary rootfs archive after Chapter 7 chroot setup", true),
        path_option("temp-system-output", '\0', "",
                    "Output path for the temporary Chapter 7 system archive "
                    "(default: from distro.toml, else ./alfs-temp-system.tar.zst)",
                    true),
        keep_tree,
        flag_option("no-track-files", "Disable per-package installed file tracking", true),
        track_method,
        flag_option("skip-tool-check", "Do not check host programs before building (see 'doctor')",
                    true),
        package_format,
        package_dir_option(),
        flag_option("dry-run", "Print commands without executing", true),
        flag_option("no-cascade", "Do not rebuild dependent packages when a dependency changes",
                    true),
        accept_system_config};
    std::vector<OptionSpec> adaptive = adaptive_jobs_options();
    const std::vector<OptionSpec> tree = build_tree_options();
    adaptive.insert(adaptive.end(), tree.begin(), tree.end());
    advanced.insert(advanced.begin() + 1, adaptive.begin(), adaptive.end());
    for (OptionSpec &option : advanced)
    {
        option.advanced = true;
    }
    options.insert(options.end(), advanced.begin(), advanced.end());
    return {.name = "build",
            .summary = "Execute a build-plan directory inside isolated namespaces",
            .options = std::move(options)};
}

/// @brief Describes the `--plan`, `--rootfs`, and `--logs` options that locate a build.
/// @return Common options in display order.
/// @throws None.
std::vector<OptionSpec> build_location_options()
{
    return {path_option("plan", 'p', std::string(kDefaultPlanDirectory),
                        "Input build-plan directory", false),
            path_option("rootfs", '\0', "/mnt/lfs", "Target LFS rootfs directory", false),
            path_option("logs", '\0', "./logs", "Directory containing build-state.json", false)};
}

/// @brief Builds the description of `status`.
/// @return Options of `status`; plan, rootfs, logs, and test level are common.
/// @throws None.
CommandSpec make_status_spec()
{
    std::vector<OptionSpec> options = build_location_options();
    options.push_back(configured_option("test-level", OptionType::Choice,
                                        {"none", "critical", "all"}, kTestLevelKey,
                                        "Preview package tests: none, critical, or all"));
    OptionSpec verbose = flag_option("verbose", "List all nodes, including skipped nodes", true);
    verbose.short_flag = 'v';
    options.insert(
        options.end(),
        {config_option("Optional configuration for default test level"),
         path_option("opt-blacklist", '\0', "rules/opt_blacklist.toml",
                     "TOML package list that disables optimization flags", true),
         flag_option("tests", "Shorthand for --test-level all", true),
         flag_option("no-cascade", "Preview without rebuilding dependent packages", true),
         verbose});
    return {.name = "status",
            .summary = "Inspect build progress and preview --resume actions",
            .options = std::move(options)};
}

/// @brief Builds the description of `report`.
/// @return Options of `report`.
/// @throws None.
CommandSpec make_report_spec()
{
    std::vector<OptionSpec> options = build_location_options();
    OptionSpec all = flag_option("all", "Show all nodes in execution order", true);
    all.short_flag = 'a';
    options.push_back(all);
    return {.name = "report",
            .summary = "Generate an actual vs. estimated SBU and disk-space report from build logs",
            .options = std::move(options)};
}

/// @brief Builds the description of `kernel-options`.
/// @return Options of `kernel-options`.
/// @throws None.
CommandSpec make_kernel_options_spec()
{
    OptionSpec fragment =
        path_option("fragment", 'f', "",
                    "Also write the options as a Kconfig fragment (CONFIG_X=y) to this file, "
                    "for scripts/kconfig/merge_config.sh",
                    false);
    fragment.overwrites = true;
    return {.name = "kernel-options",
            .summary = "List the kernel options the planned packages ask for, one per symbol",
            .options = {path_option("plan", 'p', std::string(kDefaultPlanDirectory),
                                    "Input build-plan directory", false),
                        std::move(fragment)}};
}

/// @brief Builds the description of `prefetch`.
///
/// @details Like `build`, the sources directory defaults to `<rootfs>/sources`,
/// so `--rootfs` alone stages the sources where a build of that rootfs looks
/// for them; `--sources` names another directory instead. The prefetched source
/// cache is `--source-cache-dir`, as in `build` and `add`; the older name
/// `--cache-dir` (which means `[build].cache_dir` there) is only a hidden alias
/// registered by the command line (`src/cli/PrefetchCommand.cpp`).
///
/// @return Options of `prefetch`.
/// @throws None.
CommandSpec make_prefetch_spec()
{
    OptionSpec rootfs =
        path_option("rootfs", '\0', "/mnt/lfs",
                    "Target LFS rootfs directory; sources go to its sources/ directory", false);
    rootfs.excludes = {"sources"};
    const OptionSpec sources = path_option(
        "sources", 's', "",
        "Directory that receives the source artifacts (default: <rootfs>/sources)", false);
    OptionSpec cache = source_cache_dir_option();
    cache.advanced = false;
    OptionSpec jobs = configured_option("jobs", OptionType::Integer, {}, "",
                                        "Parallel prefetch workers (1-16, default 4)");
    jobs.short_flag = 'j';
    return {.name = "prefetch",
            .summary = "Download and checksum-verify every plan source artifact in parallel",
            .options = {
                path_option("plan", 'p', std::string(kDefaultPlanDirectory),
                            "Input build-plan directory", false),
                rootfs, sources, cache, jobs,
                flag_option("verify-only", "Verify local sources and cache without downloading"),
                config_option("Optional configuration for source and mirror defaults")}};
}

/// @brief Describes an `image` option whose menu default is an `[image]` setting.
/// @param name Long name.
/// @param type Option type.
/// @param choices Allowed values of a Choice.
/// @param setting Name of the setting in `[image]`.
/// @param help Help text.
/// @return Option without a command-line default.
/// @throws None.
OptionSpec image_option(std::string name, OptionType type, std::vector<std::string> choices,
                        const std::string &setting, std::string help)
{
    return configured_option(std::move(name), type, std::move(choices),
                             std::string(kImageKeyPrefix) + setting, std::move(help));
}

/// @brief Describes the advanced options of `image`.
/// @return Options folded away in the menu.
/// @throws None.
std::vector<OptionSpec> image_advanced_options()
{
    std::vector<OptionSpec> advanced = {
        image_option("size", OptionType::Text, {}, "size",
                     "Disk size, for example auto, 4G, or 8192M"),
        image_option("esp-size", OptionType::Integer, {}, "esp_size_mb",
                     "EFI System Partition size in MiB"),
        image_option("cmdline", OptionType::Text, {}, "kernel_cmdline",
                     "Kernel command line for the generated image"),
        flag_option("no-initramfs", "Do not generate an initramfs when none exists"),
        path_option("logs", '\0', "./logs", "Build logs, for a rootfs without an ownership map",
                    true),
        config_option("Optional distro configuration")};
    for (OptionSpec &option : advanced)
    {
        option.advanced = true;
    }
    return advanced;
}

/// @brief Builds the description of `image`.
/// @return Options of `image`.
/// @throws None.
CommandSpec make_image_spec()
{
    OptionSpec output =
        image_option("output", OptionType::Path, {}, "output", "Output disk image file");
    output.short_flag = 'o';
    output.value_name = "PATH";
    output.overwrites = true;
    // No menu default: an unset format follows the output suffix (.qcow2), then distro.toml.
    OptionSpec format = configured_option(
        "format", OptionType::Choice, {"raw", "qcow2"}, "",
        "Image format: raw or qcow2 (default: the output suffix, then distro.toml)");
    format.short_flag = 'f';
    std::vector<OptionSpec> options = {
        path_option("plan", 'p', std::string(kDefaultPlanDirectory), "Input build-plan directory",
                    false),
        path_option("rootfs", '\0', "/mnt/lfs", "Built target root filesystem", false),
        output,
        format,
        image_option("boot", OptionType::Choice, {"hybrid", "uefi", "bios"}, "boot_mode",
                     "Boot mode: hybrid, uefi, or bios"),
        flag_option("dry-run", "Print the planned image layout without writing files")};
    const std::vector<OptionSpec> advanced = image_advanced_options();
    options.insert(options.end(), advanced.begin(), advanced.end());
    return {.name = "image",
            .summary = "Create a rootless bootable disk image from a built rootfs",
            .options = std::move(options)};
}

/// @brief Builds the description of `pack`.
/// @return Options of `pack`.
/// @throws None.
CommandSpec make_pack_spec()
{
    OptionSpec format =
        configured_option("format", OptionType::Choice, {"tar.zst", "deb", "pacman"},
                          kPackageFormatKey, "Binary package format (tar.zst, deb, pacman)");
    format.short_flag = 'f';
    format.required = true;
    OptionSpec out =
        path_option("out", 'o', "./packages", "Output directory for binary packages", false);
    out.config_key = std::string(kPackageDirKey);
    return {
        .name = "pack",
        .summary = "Export binary packages from saved package manifests",
        .options = {path_option("plan", 'p', std::string(kDefaultPlanDirectory),
                                "Input build-plan directory", false),
                    path_option("rootfs", '\0', "/mnt/lfs", "Target LFS rootfs directory", false),
                    format, out,
                    path_option("logs", '\0', "./logs",
                                "Build logs directory with legacy manifests/", true)}};
}

/// @brief Builds the description of `deploy`.
/// @return Options of `deploy`.
/// @throws None.
CommandSpec make_deploy_spec()
{
    OptionSpec target = path_option("to", 't', "",
                                    "Mounted target directory to deploy onto (a USB or disk "
                                    "partition)",
                                    false);
    target.required = true;
    target.dangerous = true;
    OptionSpec remove = flag_option("delete", "Remove target files the rootfs no longer has");
    remove.dangerous = true;
    OptionSpec force =
        flag_option("force", "Deploy into a non-empty directory that holds no system", true);
    force.dangerous = true;
    OptionSpec unmounted =
        flag_option("allow-unmounted", "Deploy into a directory that is not a mount point", true);
    unmounted.dangerous = true;
    return {
        .name = "deploy",
        .summary = "Copy a staged rootfs onto its mounted target, writing only what changed",
        .options = {path_option("rootfs", '\0', "/mnt/lfs", "Staged LFS rootfs directory", false),
                    target, remove, flag_option("dry-run", "Count the changes only"),
                    path_option("logs", '\0', "./logs",
                                "Build logs, for a rootfs without an ownership map", true),
                    force, unmounted}};
}
} // namespace

const CommandSpec &deploy_command_spec()
{
    static const CommandSpec spec = make_deploy_spec();
    return spec;
}

const CommandSpec &prefetch_command_spec()
{
    static const CommandSpec spec = make_prefetch_spec();
    return spec;
}

const CommandSpec &image_command_spec()
{
    static const CommandSpec spec = make_image_spec();
    return spec;
}

const CommandSpec &pack_command_spec()
{
    static const CommandSpec spec = make_pack_spec();
    return spec;
}

const CommandSpec &build_command_spec()
{
    static const CommandSpec spec = make_build_spec();
    return spec;
}

const CommandSpec &status_command_spec()
{
    static const CommandSpec spec = make_status_spec();
    return spec;
}

const CommandSpec &report_command_spec()
{
    static const CommandSpec spec = make_report_spec();
    return spec;
}

const CommandSpec &kernel_options_command_spec()
{
    static const CommandSpec spec = make_kernel_options_spec();
    return spec;
}

const CommandSpec &plan_command_spec()
{
    static const CommandSpec spec = make_plan_spec();
    return spec;
}

const CommandSpec &doctor_command_spec()
{
    static const CommandSpec spec = make_doctor_spec();
    return spec;
}

const CommandSpec &fetch_command_spec()
{
    static const CommandSpec spec = make_fetch_spec();
    return spec;
}

const CommandSpec &check_command_spec()
{
    static const CommandSpec spec = make_check_spec();
    return spec;
}

std::vector<const CommandSpec *> command_catalog()
{
    return {&fetch_command_spec(),    &custom_add_command_spec(),     &custom_update_command_spec(),
            &check_command_spec(),    &doctor_command_spec(),         &plan_command_spec(),
            &prefetch_command_spec(), &build_command_spec(),          &status_command_spec(),
            &report_command_spec(),   &kernel_options_command_spec(), &image_command_spec(),
            &pack_command_spec(),     &deploy_command_spec(),         &installed_command_spec(),
            &files_command_spec(),    &owner_command_spec(),          &add_command_spec(),
            &remove_command_spec()};
}

const CommandSpec *find_command_spec(std::string_view name)
{
    for (const CommandSpec *spec : command_catalog())
    {
        if (spec->name == name)
        {
            return spec;
        }
    }
    return nullptr;
}

std::optional<std::string> config_setting_label(std::string_view config_key)
{
    static const std::vector<std::string_view> image_settings = {
        "output", "format", "boot_mode", "size", "esp_size_mb", "kernel_cmdline"};
    if (config_key == kJobsKey)
    {
        return std::string("[distro] jobs");
    }
    if (config_key == kTestLevelKey || config_key == kSourceCacheKey ||
        config_key == kPackageFormatKey || config_key == kPackageDirKey ||
        config_key == kTrackMethodKey)
    {
        return "[build] " + std::string(config_key.substr(config_key.find('.') + 1));
    }
    if (config_key.starts_with(kImageKeyPrefix) &&
        std::ranges::find(image_settings, config_key.substr(kImageKeyPrefix.size())) !=
            image_settings.end())
    {
        return "[image] " + std::string(config_key.substr(kImageKeyPrefix.size()));
    }
    return std::nullopt;
}

std::optional<std::string> config_option_default(const OptionSpec &option,
                                                 const DistroConfig &config,
                                                 const std::string &config_path)
{
    if (option.config_key == kConfigFileKey)
    {
        return config_path;
    }
    if (option.config_key == kBaseBookKey)
    {
        const bool multilib = config.profile == "glfs" || config.profile.ends_with("mlfs");
        return std::string(multilib ? "mlfs" : "lfs");
    }
    if (option.config_key == kJobsKey)
    {
        return std::to_string(config.jobs);
    }
    if (option.config_key == kTestLevelKey)
    {
        return config.test_level;
    }
    if (option.config_key.starts_with(kImageKeyPrefix))
    {
        return image_setting(option.config_key.substr(kImageKeyPrefix.size()), config);
    }
    return build_setting(option.config_key, config);
}

} // namespace alfs::core
