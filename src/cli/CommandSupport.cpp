#include "CommandSupport.hpp"

#include "alfs/core/ArchRules.hpp"
#include "alfs/core/BookSource.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/core/KernelVersion.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/HostTools.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/KernelRelease.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/utsname.h>

namespace alfs::cli
{
namespace
{
/// @brief Names this host's architecture.
/// @return The machine field of uname() (`x86_64`, `aarch64`, ...), or empty when it fails.
/// @throws None.
std::string host_machine()
{
    struct utsname name{};
    return ::uname(&name) == 0 ? std::string(name.machine) : std::string();
}

/// @brief Tells whether this host builds systems for an architecture.
/// @details The books build for the host's architecture; an x86_64 alfs-builder also builds
/// 32-bit x86 systems (i686, i586), whose chroot steps run as 32-bit programs.
/// @param target_arch Plan or configuration `target_arch`.
/// @param machine This host's architecture (host_machine()).
/// @return True for the host's own architecture and for a 32-bit x86 one on x86_64.
/// @throws None.
bool host_builds_arch(std::string_view target_arch, std::string_view machine)
{
    return target_arch == machine ||
           runner::target_abi_for_arch(target_arch) == runner::TargetAbi::Ia32;
}

/// @brief Explains which architectures this host builds.
/// @param machine This host's architecture (host_machine()).
/// @return Sentence part for error messages.
/// @throws None.
std::string buildable_archs_text(std::string_view machine)
{
    const std::string host = machine.empty() ? std::string("its own") : std::string(machine);
    return runner::builds_ia32_systems()
               ? "this host builds " + host + " systems and 32-bit x86 ones (i686, i586)"
               : "this host builds only " + host + " systems";
}

/// @brief Refuses a target CPU this host cannot build for.
///
/// @details The books build for the host's architecture (on an x86_64 host also for i686 and
/// i586), and configure checks and test suites run the code they compile, so the host
/// processor needs every extension the preset's code may use. A host whose /proc/cpuinfo
/// lists no flags is only warned about.
///
/// @param config Configuration with `target_arch`.
/// @param cpu The preset `target_cpu` names.
/// @throws std::runtime_error If this host does not build for `target_arch` or the host
///         processor lacks an extension of the preset.
void require_host_builds_cpu(const core::DistroConfig &config, const core::CpuPreset &cpu)
{
    const std::string machine = host_machine();
    if (!host_builds_arch(config.target_arch, machine))
        throw std::runtime_error("target_arch '" + config.target_arch + "' (CPU preset " + cpu.id +
                                 ") cannot be built here: " + buildable_archs_text(machine));
    const std::ifstream cpuinfo_file("/proc/cpuinfo");
    std::ostringstream cpuinfo;
    cpuinfo << cpuinfo_file.rdbuf();
    const std::set<std::string> flags = core::cpuinfo_flags(cpuinfo.str());
    if (flags.empty())
    {
        std::cerr << "[WARN] /proc/cpuinfo lists no processor flags; not checking that this "
                     "host runs code for CPU preset "
                  << cpu.id << '\n';
        return;
    }
    const std::vector<std::string> missing = core::missing_cpu_features(cpu, flags);
    if (missing.empty())
        return;
    std::string names;
    for (const std::string &feature : missing)
        names += (names.empty() ? "" : ", ") + feature;
    throw std::runtime_error("This host's processor lacks " + names + " of CPU preset " + cpu.id +
                             " (" + cpu.name +
                             "); a build runs the programs it compiles (configure checks, test "
                             "suites), so it would fail");
}
} // namespace

CLI::IsMember test_level_validator()
{
    return CLI::IsMember(std::vector<std::string>{"none", "critical", "all"});
}

CLI::IsMember track_method_validator()
{
    return CLI::IsMember(std::vector<std::string>{"auto", "overlay", "snapshot"});
}

core::DistroConfig load_distro_config(const std::string &path)
{
    core::DistroConfig config = core::DistroConfig::load_from_file(path);
    for (const std::string &warning : config.load_warnings)
    {
        std::cerr << "[WARN] " << warning << '\n';
    }
    return config;
}

core::DistroConfig load_config_if_present(const std::string &path)
{
    if (std::filesystem::exists(path))
    {
        return load_distro_config(path);
    }
    return {};
}

bool config_file_present(const core::OptionValues &values)
{
    const std::string path = values.text("config");
    std::error_code error;
    if (std::filesystem::exists(path, error))
        return true;
    if (values.given("config"))
        throw std::runtime_error("Configuration file " + path +
                                 " does not exist (given with --config)");
    return false;
}

core::DistroConfig load_config_option(const core::OptionValues &values)
{
    return config_file_present(values) ? load_distro_config(values.text("config"))
                                       : core::DistroConfig{};
}

void resolve_kernel_version(const core::DistroConfig &config)
{
    if (config.kernel_version == "book")
    {
        return;
    }
    runner::EventStream &events = runner::EventStream::process();
    const std::string label = "Kernel version " + config.kernel_version;
    const std::optional<core::KernelLock> current = core::matching_kernel_lock(config);
    if (current && core::is_explicit_kernel_version(config.kernel_version))
    {
        events.step("kernel", label, "ok", "locked at " + current->version);
        return;
    }
    events.step("kernel", label, "running", "asking kernel.org");
    try
    {
        const core::KernelLock lock = runner::resolve_kernel_lock(
            config.kernel_version,
            runner::http_text_fetcher(config.download_timeout, config.download_retries),
            [&config](const std::string &url)
            {
                runner::HttpDownloadOptions options;
                options.connect_timeout_seconds = config.download_timeout;
                return runner::http_content_length(url, options);
            });
        core::write_kernel_lock(core::version_lock_path(config), lock);
        std::cout << "Kernel " << config.kernel_version << " resolved to " << lock.version
                  << (current && current->version != lock.version
                          ? " (was " + current->version + ")"
                          : std::string())
                  << "; recorded in " << core::version_lock_path(config).string() << "\n";
        events.step("kernel", label, "ok", lock.version);
    }
    catch (const std::exception &error)
    {
        events.step("kernel", label, "failed", error.what());
        throw;
    }
}

void require_kernel_lock(const core::DistroConfig &config)
{
    if (config.kernel_version == "book" || core::matching_kernel_lock(config))
    {
        return;
    }
    throw std::runtime_error("[system].kernel_version '" + config.kernel_version +
                             "' is not resolved yet (no matching entry in " +
                             core::version_lock_path(config).string() +
                             "); run alfs-builder fetch first");
}

void apply_build_tree_placement(const std::string &placement, const std::string &directory,
                                const core::DistroConfig &config, runner::BuildOptions &build)
{
    const std::string &name = placement.empty() ? config.build_tree_placement : placement;
    const std::optional<runner::BuildTreePlacement> parsed =
        runner::parse_build_tree_placement(name);
    if (!parsed)
        throw std::runtime_error("Unknown build tree placement '" + name +
                                 "': expected sources, auto, ram, or disk");
    build.build_tree_placement = *parsed;
    const std::string &fast_disk = directory.empty() ? config.build_tree_dir : directory;
    build.build_tree_dir = fast_disk.empty()
                               ? std::filesystem::path{}
                               : std::filesystem::absolute(fast_disk).lexically_normal();
    if (build.build_tree_placement == runner::BuildTreePlacement::Disk &&
        build.build_tree_dir.empty())
        throw std::runtime_error("Build tree placement 'disk' needs a fast disk directory: set "
                                 "[build].build_tree_dir or --build-tree-dir");
}

core::PlaceholderRules load_placeholder_rules(const std::string &rules_path)
{
    return core::PlaceholderRules::load_from_file(std::filesystem::path(rules_path).parent_path() /
                                                  "placeholders.toml");
}

namespace
{
/// @brief Parses one book checkout with the configured placeholders and locale.
/// @param config Distribution settings.
/// @param placeholder_rules Aliases and defaults of book placeholders.
/// @details The base book gets the kernel version override of a matching version lock.
/// @details BLFS gets the `[books].blfs_overlay` directories.
/// @param directory Book checkout to parse.
/// @param source Book the checkout holds.
/// @param warnings Receives the loader's warnings; nullptr prints them to standard error.
/// @return Parsed nodes; empty when @p directory does not exist.
/// @throws std::runtime_error If a book XML file is invalid or an overlay directory is missing.
std::vector<core::PackageNode> load_book(const core::DistroConfig &config,
                                         const core::PlaceholderRules &placeholder_rules,
                                         const std::string &directory, core::BookSource source,
                                         std::vector<std::string> *warnings = nullptr)
{
    auto loader = parser::make_book_loader(source, config.init_system, config.paper_size,
                                           {.set = config.locale_set, .locale = config.locale},
                                           placeholder_rules.values_for(source, config));
    if (source == core::BookSource::LFS || source == core::BookSource::MLFS)
    {
        // Without a matching lock (not fetched yet) the book's kernel is shown;
        // `plan` refuses that case through require_kernel_lock().
        if (const std::optional<core::KernelLock> lock = core::matching_kernel_lock(config))
        {
            loader->set_overrides(
                core::kernel_book_overrides(*lock, config.kernel_headers == "same"));
        }
    }
    if (source == core::BookSource::BLFS && !config.blfs_overlay.empty())
    {
        core::BookOverrides overlay;
        overlay.overlay_dirs.assign(config.blfs_overlay.begin(), config.blfs_overlay.end());
        loader->set_overrides(std::move(overlay));
    }
    std::vector<core::PackageNode> nodes = loader->load_book_directory(directory);
    for (const std::string &warning : loader->warnings())
    {
        if (warnings != nullptr)
            warnings->push_back(warning);
        else
            std::cerr << "[WARN] " << warning << "\n";
    }
    return nodes;
}

/// @brief Prints the failed checks as `[ERROR]` and the warnings as `[WARN]` lines.
/// @param results Host check results.
/// @throws None.
void print_host_check_problems(const std::vector<runner::HostCheckResult> &results)
{
    for (const auto &result : results)
    {
        if (result.status == runner::CheckStatus::Ok)
        {
            continue;
        }
        std::cerr << (result.status == runner::CheckStatus::Failed ? "[ERROR] " : "[WARN] ")
                  << result.label << ": " << result.detail << '\n';
    }
}
} // namespace

std::vector<core::PackageNode> load_base_book(const core::DistroConfig &config,
                                              const core::PlaceholderRules &placeholder_rules,
                                              std::vector<std::string> *warnings)
{
    return core::profile_uses_mlfs_base(config.profile)
               ? load_book(config, placeholder_rules, config.mlfs_dir, core::BookSource::MLFS,
                           warnings)
               : load_book(config, placeholder_rules, config.lfs_dir, core::BookSource::LFS,
                           warnings);
}

std::vector<core::PackageNode>
load_configured_packages(const core::DistroConfig &config,
                         const core::PlaceholderRules &placeholder_rules,
                         std::vector<std::string> *warnings, CustomLocks custom_locks)
{
    parser::BookFetcher::validate_repositories(config);
    std::vector<core::PackageNode> packages = load_base_book(config, placeholder_rules, warnings);
    for (const auto &[directory, source] : {std::pair{config.blfs_dir, core::BookSource::BLFS},
                                            std::pair{config.glfs_dir, core::BookSource::GLFS},
                                            std::pair{config.slfs_dir, core::BookSource::SLFS}})
    {
        auto loaded = load_book(config, placeholder_rules, directory, source, warnings);
        packages.insert(packages.end(), loaded.begin(), loaded.end());
    }
    if (!config.custom_file.empty())
    {
        std::vector<std::string> unlocked;
        auto custom_packages = parser::BookLoader::load_custom_packages(
            config.custom_file, custom_locks == CustomLocks::Optional ? &unlocked : nullptr);
        packages.insert(packages.end(), custom_packages.begin(), custom_packages.end());
        for (const std::string &warning : unlocked)
        {
            if (warnings != nullptr)
                warnings->push_back(warning);
            else
                std::cerr << "[WARN] " << warning << "\n";
        }
    }
    return packages;
}

core::BuildPlan resolve_plan(const std::vector<core::PackageNode> &packages,
                             const core::DistroConfig &config, const std::string &rules_path,
                             const std::string &optional_flags_path)
{
    parser::DependencyResolver resolver;
    resolver.load_cycle_breakers(rules_path);
    const std::filesystem::path effective_optional_flags =
        optional_flags_path.empty()
            ? std::filesystem::path(rules_path).parent_path() / "optional_flags.toml"
            : std::filesystem::path(optional_flags_path);
    resolver.load_optional_flag_rules(effective_optional_flags);
    resolver.load_arch_rules(std::filesystem::path(rules_path).parent_path() / "arch_rules.toml");
    // The preset points into the catalog, so the catalog lives until the plan is resolved.
    std::optional<core::CpuPresetCatalog> catalog;
    const core::CpuPreset *cpu = nullptr;
    if (!config.target_cpu.empty())
    {
        catalog.emplace(core::load_cpu_presets(config));
        cpu = core::resolve_target_cpu(config, *catalog);
    }
    resolver.set_arch_target(core::make_arch_target(config.target_arch, cpu));
    core::BuildPlan plan = resolver.resolve(packages, config);
    if (config.kernel_package_options)
    {
        core::apply_kernel_package_options(plan);
    }
    // A 32-bit x86 plan builds an i386 kernel for the target processor.
    core::apply_kernel_cpu_settings(
        plan, core::kernel_cpu_family(plan.target_arch, cpu != nullptr ? cpu->kernel_cpu : ""));
    return plan;
}

void attach_host_setup(core::BuildPlan &plan, const std::string &host_book, bool uses_mlfs_base,
                       const std::string &init_system)
{
    plan.host_requirements_book = uses_mlfs_base ? "mlfs" : "lfs";
    plan.host_requirements_script = parser::HostRequirements::extract_script(host_book);
    parser::BookLoader::extract_bootstrap_setup(host_book, init_system, plan);
    for (auto &entry : plan.nodes)
    {
        core::PackageNode &node = entry.second;
        if (node.context == core::ExecContext::HostCrossUser)
        {
            node.env_preamble = plan.host_cross_env_script;
        }
    }
}

core::OptimizationFlags configured_optimization_flags(const core::DistroConfig &config,
                                                      TargetCpuCheck check)
{
    if (config.target_cpu.empty())
        return config.effective_optimization_flags(nullptr);
    const core::CpuPresetCatalog catalog = core::load_cpu_presets(config);
    for (const std::string &warning : catalog.warnings())
        std::cerr << "[WARN] " << warning << '\n';
    const core::CpuPreset *cpu = core::resolve_target_cpu(config, catalog);
    if (check == TargetCpuCheck::Host)
    {
        require_host_builds_cpu(config, *cpu);
    }
    else if (check == TargetCpuCheck::Warn)
    {
        try
        {
            require_host_builds_cpu(config, *cpu);
        }
        catch (const std::runtime_error &error)
        {
            std::cerr << "[WARN] " << error.what() << '\n';
        }
    }
    return config.effective_optimization_flags(cpu);
}

void require_host_builds_arch(const std::string &target_arch, bool live, bool check_tools)
{
    const std::string machine = host_machine();
    if (target_arch.empty() || target_arch == machine)
        return;
    if (!host_builds_arch(target_arch, machine))
        throw std::runtime_error("The plan builds a system for target_arch '" + target_arch +
                                 "', but " + buildable_archs_text(machine) + ".");
    if (live)
        throw std::runtime_error("Live mode installs into this running " + machine +
                                 " system, but the plan builds a 32-bit x86 system "
                                 "(target_arch " +
                                 target_arch + ").");
    if (!check_tools)
        return;
    runner::HostCheckOptions options;
    options.features = {runner::ToolFeature::Ia32};
    options.target_arch = target_arch;
    const auto results = runner::run_host_checks(options);
    print_host_check_problems(results);
    if (!runner::host_checks_passed(results))
        throw std::runtime_error(
            "This host cannot build the plan's 32-bit x86 system (target_arch " + target_arch +
            "); run 'alfs-builder doctor --feature ia32' for details (or "
            "pass --skip-tool-check).");
}

void require_host_tools(bool live)
{
    runner::HostCheckOptions options;
    options.features = {runner::ToolFeature::Core};
    if (live)
    {
        options.features.insert(runner::ToolFeature::Live);
    }
    options.rootless = !live;
    const auto results = runner::run_host_checks(options);
    print_host_check_problems(results);
    if (!runner::host_checks_passed(results))
    {
        throw std::runtime_error(
            "Required host programs are missing or too old; run 'alfs-builder doctor' for "
            "details (or pass --skip-tool-check).");
    }
}

} // namespace alfs::cli
