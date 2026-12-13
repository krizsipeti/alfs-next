#include "alfs/core/Config.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/tui/ConfigMenu.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"
#include "alfs/runner/ImageBuilder.hpp"
#include "alfs/runner/HostTools.hpp"
#include "alfs/runner/TargetSystem.hpp"
#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <unistd.h>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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
            output << std::fixed << std::setprecision(2)
                   << estimate_mb / 1024.0 << " GB";
        }
        else
        {
            output << std::fixed << std::setprecision(1)
                   << estimate_mb << " MB";
        }
        return output.str();
    }

    /// @brief Runs the selected LFS or MLFS book's host requirements check.
    ///
    /// @param book_name Display name of the selected book.
    /// @param book_directory Path to the book checkout.
    /// @throws std::runtime_error If the check or book processing fails.
    void run_host_check(const std::string &book_name, const std::string &book_directory)
    {
        std::cout << "Checking host requirements using the " << book_name << " book...\n";
        const auto result = alfs::parser::HostRequirements::run(book_directory);
        std::cout << result.output;
        if (!result.passed)
            throw std::runtime_error(book_name + " host requirements check failed.");
    }

    /// @brief Prints a one-line summary of a source prefetch run.
    ///
    /// @param summary Counters collected while staging the plan's artifacts.
    /// @param failed_artifacts Filenames that could not be provided or verified.
    /// @return None.
    /// @throws None.
    void print_prefetch_summary(const alfs::runner::PrefetchSummary &summary,
                                const std::vector<std::string> &failed_artifacts)
    {
        std::cout << "[PREFETCH] Total: " << summary.total_unique
                  << ", Valid: " << summary.already_valid
                  << ", Cache: " << summary.copied_from_cache
                  << ", Downloaded: " << summary.downloaded
                  << ", Failed: " << summary.failed << '\n';
        for (const std::string &filename : failed_artifacts)
            std::cerr << "[PREFETCH] Failed artifact: " << filename << '\n';
        std::cout << std::flush;
    }

    /// @brief Loads all configured books and optional custom package definitions.
    ///
    /// @param config Distribution settings naming the book checkouts.
    /// @return Parsed package nodes from every configured source.
    /// @throws std::runtime_error If a repository or book XML file is invalid.
    std::vector<alfs::core::PackageNode> load_configured_packages(
        const alfs::core::DistroConfig &config)
    {
        alfs::parser::BookFetcher::validate_repositories(config);
        std::vector<alfs::core::PackageNode> packages;
        for (const auto &[directory, source] : {
                 std::pair{config.lfs_dir, alfs::core::BookSource::LFS},
                 std::pair{config.mlfs_dir, alfs::core::BookSource::MLFS},
                 std::pair{config.blfs_dir, alfs::core::BookSource::BLFS},
                 std::pair{config.glfs_dir, alfs::core::BookSource::GLFS},
                 std::pair{config.slfs_dir, alfs::core::BookSource::SLFS}})
        {
            auto loader = alfs::parser::make_book_loader(
                source, config.init_system, config.paper_size);
            auto loaded = loader->load_book_directory(directory);
            packages.insert(
                packages.end(), loaded.begin(), loaded.end());
        }
        if (!config.custom_file.empty())
        {
            auto custom_packages =
                alfs::parser::BookLoader::load_custom_packages(config.custom_file);
            packages.insert(
                packages.end(), custom_packages.begin(), custom_packages.end());
        }
        return packages;
    }

    /// @brief Refuses to start a build when required host programs are missing.
    ///
    /// @details Runs the "core" checks of `doctor` (programs, versions, kernel,
    /// and for staged targets a rootless sandbox test). Warnings are printed but
    /// do not stop the build.
    ///
    /// @param live True for live mode (no rootless sandbox checks; setpriv).
    /// @throws std::runtime_error When a required check fails.
    void require_host_tools(bool live)
    {
        alfs::runner::HostCheckOptions options;
        options.features = {alfs::runner::ToolFeature::Core};
        if (live)
            options.features.insert(alfs::runner::ToolFeature::Live);
        options.rootless = !live;
        const auto results = alfs::runner::run_host_checks(options);
        for (const auto &result : results)
        {
            if (result.status == alfs::runner::CheckStatus::Ok)
                continue;
            std::cerr << (result.status == alfs::runner::CheckStatus::Failed ? "[ERROR] " : "[WARN] ")
                      << result.label << ": " << result.detail << '\n';
        }
        if (!alfs::runner::host_checks_passed(results))
            throw std::runtime_error(
                "Required host programs are missing or too old; run 'alfs-builder doctor' for "
                "details (or pass --skip-tool-check).");
    }
} // namespace

/// @brief Command-line entry point for planning and executing builds.
///
/// @param argc Number of command-line arguments.
/// @param argv Command-line argument values.
/// @return The command exit code.
/// @throws None.
int main(int argc, char **argv)
{
    CLI::App app{"alfs-next: Modern Unified LFS/MLFS/BLFS/GLFS/SLFS Builder"};
    app.set_help_flag("-h,--help", "Print this help message and exit");
    app.require_subcommand(1);

    std::string cfg_path = "distro.toml";
    bool fetch_books = false;
    bool update_books = false;

    auto *fetch_cmd = app.add_subcommand("fetch", "Clone or update LFS/MLFS/BLFS/GLFS/SLFS XML book repositories");
    fetch_cmd->add_option("-c,--config", cfg_path, "Path to distro.toml");
    fetch_cmd->add_flag("-u,--update", update_books, "Pull latest commits if repositories already exist");

    auto *menu_cmd = app.add_subcommand("menu", "Interactive TUI package & distro configurator");
    menu_cmd->add_option("-c,--config", cfg_path, "Path to distro.toml");
    menu_cmd->add_flag("--fetch-books", fetch_books, "Clone missing XML books before opening menu");

    std::string check_book;
    auto *check_cmd = app.add_subcommand("check", "Run only the LFS or MLFS host requirements script");
    check_cmd->add_option("--book", check_book, "Book to check (lfs or mlfs)")
        ->required()
        ->check(CLI::IsMember(std::vector<std::string>{"lfs", "mlfs"}));
    check_cmd->add_option("-c,--config", cfg_path, "Configuration containing the book directory");

    std::vector<std::string> doctor_features;
    bool doctor_all = false;
    bool doctor_live = false;
    bool doctor_no_probe = false;
    auto *doctor_cmd = app.add_subcommand(
        "doctor", "Check the host programs, versions, and kernel features alfs-next needs");
    doctor_cmd->add_option("--feature", doctor_features,
                           "Feature to check: core, overlay, fetch, image, live "
                           "(default: core, overlay, fetch)")
        ->check(CLI::IsMember(std::vector<std::string>{
            "core", "overlay", "fetch", "image", "live"}));
    doctor_cmd->add_flag("--all", doctor_all, "Check every feature");
    doctor_cmd->add_flag("--live", doctor_live,
                         "Check for live mode (running system, root) instead of rootless builds");
    doctor_cmd->add_flag("--no-probe", doctor_no_probe,
                         "Only look for programs; do not start test sandboxes");

    std::string plan_out = "build-plan";
    std::string rules_path = "rules/cycle_breakers.toml";
    std::string optional_flags_path;
    auto *plan_cmd = app.add_subcommand("plan", "Resolve multi-book XML into a content-addressed build-plan directory");
    plan_cmd->add_option("-c,--config", cfg_path, "Input distro.toml");
    plan_cmd->add_option("-o,--out", plan_out, "Output build-plan directory");
    plan_cmd->add_option("-r,--rules", rules_path, "Cycle breaker TOML rules");
    plan_cmd->add_option("--optional-flags", optional_flags_path, "Optional dependency flags TOML");
    plan_cmd->add_flag("--fetch-books", fetch_books, "Clone missing XML books before resolving plan");

    std::string plan_in = "build-plan";
    alfs::runner::BuildOptions build_opts;
    int jobs_override = 0;
    bool no_cascade = false;
    bool no_track_files = false;
    bool build_tests_shorthand = false;
    bool status_tests_shorthand = false;
    std::string build_pkg_format;
    std::string build_pkg_dir;
    auto *build_cmd = app.add_subcommand("build", "Execute a build-plan directory inside isolated namespaces");
    build_cmd->add_option("-p,--plan", plan_in, "Input build-plan directory");
    build_cmd->add_option("-c,--config", cfg_path, "Optional build configuration for default options");
    build_cmd->add_option("--rootfs", build_opts.rootfs_dir, "Target LFS rootfs directory");
    auto *cache_dir_option = build_cmd->add_option(
        "--cache-dir", build_opts.cache_dir,
        "Optional directory for caching downloaded source archives");
    build_cmd->add_option(
        "--opt-blacklist", build_opts.opt_blacklist_path,
        "TOML package list that disables optimization flags");
    build_cmd->add_option("--output", build_opts.output_file, "Output rootfs archive (.tar.zst)");
    build_cmd->add_option("--break-at", build_opts.break_at,
                          "Stop before this package node; resume later with --resume");
    auto *build_test_level_option = build_cmd->add_option(
        "--test-level", build_opts.test_level,
        "Package tests to run: none, critical, or all");
    build_test_level_option->check(
        CLI::IsMember(std::vector<std::string>{"none", "critical", "all"}));
    build_cmd->add_option("-j,--jobs", jobs_override, "Parallel build jobs (overrides config)")
        ->check(CLI::PositiveNumber);
    build_cmd->add_flag(
        "--tests", build_tests_shorthand,
        "Shorthand for --test-level all");
    build_cmd->add_flag(
        "--del-la-files", build_opts.del_la_files,
        "Delete obsolete .la files after successful chroot package builds");
    build_cmd->add_flag(
        "--strip", build_opts.strip_binaries,
        "Strip debug symbols from binaries and libraries after the build");
    build_cmd->add_flag(
        "--save-temp-system", build_opts.save_temp_system,
        "Save a temporary rootfs archive after Chapter 7 chroot setup");
    auto *temp_system_output_option = build_cmd->add_option(
        "--temp-system-output", build_opts.temp_system_output,
        "Output path for the temporary Chapter 7 system archive");
    build_cmd->add_flag(
        "--no-track-files", no_track_files,
        "Disable per-package installed file tracking");
    std::string track_method;
    const std::vector<std::string> track_methods = {"auto", "overlay", "snapshot"};
    auto *track_method_option = build_cmd->add_option(
        "--track-method", track_method,
        "File tracking method: auto (overlay when supported), overlay, or snapshot");
    track_method_option->check(CLI::IsMember(track_methods));
    bool skip_tool_check = false;
    build_cmd->add_flag("--skip-tool-check", skip_tool_check,
                        "Do not check host programs before building (see 'doctor')");
    auto *pkg_format_opt = build_cmd->add_option(
        "--package-format", build_pkg_format,
        "Binary package format (none, tar.zst, deb, pacman)");
    auto *pkg_dir_opt = build_cmd->add_option(
        "--package-dir", build_pkg_dir,
        "Output directory for generated binary packages");
    build_cmd->add_flag("--dry-run", build_opts.dry_run, "Print commands without executing");
    build_cmd->add_flag("--verbose", build_opts.verbose,
                        "Stream full build command output to the terminal");
    build_cmd->add_flag("--resume", build_opts.resume,
                        "Resume from completed build nodes in logs/build-state.json");
    build_cmd->add_flag("--no-cascade", no_cascade,
                        "Do not rebuild dependent packages when a dependency changes");

    std::string status_plan = "build-plan";
    std::string status_logs = "./logs";
    bool status_verbose = false;
    auto *status_cmd = app.add_subcommand(
        "status", "Inspect build progress and preview --resume actions");
    status_cmd->add_option("-p,--plan", status_plan, "Input build-plan directory");
    status_cmd->add_option("-c,--config", cfg_path, "Optional configuration for default test level");
    status_cmd->add_option("--rootfs", build_opts.rootfs_dir, "Target LFS rootfs directory");
    status_cmd->add_option("--logs", status_logs, "Directory containing build-state.json");
    status_cmd->add_option(
        "--opt-blacklist", build_opts.opt_blacklist_path,
        "TOML package list that disables optimization flags");
    auto *status_test_level_option = status_cmd->add_option(
        "--test-level", build_opts.test_level,
        "Preview package tests: none, critical, or all");
    status_test_level_option->check(
        CLI::IsMember(std::vector<std::string>{"none", "critical", "all"}));
    status_cmd->add_flag(
        "--tests", status_tests_shorthand,
        "Shorthand for --test-level all");
    status_cmd->add_flag("--no-cascade", no_cascade,
                         "Preview without rebuilding dependent packages");
    status_cmd->add_flag("-v,--verbose", status_verbose,
                         "List all nodes, including skipped nodes");

    std::filesystem::path installed_rootfs = "/mnt/lfs";
    bool installed_json = false;
    bool installed_explicit_only = false;
    auto *installed_cmd = app.add_subcommand(
        "installed", "List packages recorded in the target system database");
    installed_cmd->add_option(
        "--rootfs", installed_rootfs, "Target root filesystem directory");
    installed_cmd->add_flag("--json", installed_json, "Print the database as raw JSON");
    installed_cmd->add_flag(
        "--explicit-only", installed_explicit_only,
        "Show only explicitly requested add-on packages");

    std::vector<std::string> add_packages;
    std::string add_logs = "./logs";
    int add_jobs_override = 0;
    std::string add_package_format;
    std::string add_package_dir;
    bool add_no_export = false;
    bool add_reinstall = false;
    bool add_no_track_files = false;
    auto *add_cmd = app.add_subcommand(
        "add", "Install add-on packages into an existing target root filesystem");
    add_cmd->add_option("packages", add_packages,
                        "Explicit package node IDs to install")
        ->required();
    add_cmd->add_option("-c,--config", cfg_path, "Distribution configuration");
    add_cmd->add_option("-r,--rules", rules_path, "Cycle breaker TOML rules");
    add_cmd->add_option("--optional-flags", optional_flags_path, "Optional dependency flags TOML");
    auto *add_rootfs_option = add_cmd->add_option("--rootfs", build_opts.rootfs_dir,
                        "Existing target root filesystem");
    bool add_live = false;
    add_cmd->add_flag("--live", add_live,
                      "Install into the running system itself (/), as root")
        ->excludes(add_rootfs_option);
    add_cmd->add_option("--logs", add_logs, "Build logs and resume checkpoint directory");
    auto *add_cache_dir_option = add_cmd->add_option(
        "--cache-dir", build_opts.cache_dir,
        "Optional persistent source archive cache");
    add_cmd->add_option(
        "--opt-blacklist", build_opts.opt_blacklist_path,
        "TOML package list that disables optimization flags");
    auto *add_output_option = add_cmd->add_option(
        "--output", build_opts.output_file,
        "Optional final rootfs archive output (enables export)");
    add_cmd->add_option("-j,--jobs", add_jobs_override,
                        "Parallel package build jobs")
        ->check(CLI::PositiveNumber);
    auto *add_test_level_option = add_cmd->add_option(
        "--test-level", build_opts.test_level,
        "Package tests to run: none, critical, or all");
    add_test_level_option->check(
        CLI::IsMember(std::vector<std::string>{"none", "critical", "all"}));
    add_cmd->add_flag("--del-la-files", build_opts.del_la_files,
                      "Remove obsolete .la files after chroot builds");
    add_cmd->add_flag("--strip", build_opts.strip_binaries,
                      "Strip debug symbols after package builds");
    add_cmd->add_flag("--no-track-files", add_no_track_files,
                      "Disable installed-file tracking");
    auto *add_track_method_option = add_cmd->add_option(
        "--track-method", track_method,
        "File tracking method: auto (overlay when supported), overlay, or snapshot");
    add_track_method_option->check(CLI::IsMember(track_methods));
    add_cmd->add_flag("--skip-tool-check", skip_tool_check,
                      "Do not check host programs before installing (see 'doctor')");
    auto *add_package_format_option = add_cmd->add_option(
        "--package-format", add_package_format,
        "Binary package format (none, tar.zst, deb, pacman)");
    add_cmd->add_option("--package-dir", add_package_dir,
                        "Output directory for generated binary packages");
    add_cmd->add_flag("--dry-run", build_opts.dry_run,
                      "Print planned package commands without executing");
    add_cmd->add_flag("--verbose", build_opts.verbose,
                      "Stream full package command output");
    add_cmd->add_flag("--no-export", add_no_export,
                      "Do not regenerate the final rootfs archive");
    add_cmd->add_flag("--reinstall", add_reinstall,
                      "Rebuild packages already present in the installed database");

    std::vector<std::string> remove_packages;
    std::filesystem::path remove_rootfs = "/mnt/lfs";
    std::string remove_logs = "./logs";
    alfs::runner::RemovalOptions remove_options;
    auto *remove_cmd = app.add_subcommand(
        "remove", "Uninstall packages from a target root filesystem using their file manifests");
    remove_cmd->add_option("packages", remove_packages,
                           "Package node IDs to remove")
        ->required();
    auto *remove_rootfs_option =
        remove_cmd->add_option("--rootfs", remove_rootfs, "Target root filesystem directory");
    bool remove_live = false;
    remove_cmd->add_flag("--live", remove_live,
                         "Remove packages from the running system itself (/), as root")
        ->excludes(remove_rootfs_option);
    remove_cmd->add_option("--logs", remove_logs,
                           "Build logs directory containing manifests/ and build-state.json");
    remove_cmd->add_flag("-r,--recursive", remove_options.recursive,
                         "Also remove installed packages that depend on the given ones");
    remove_cmd->add_flag("--autoremove", remove_options.autoremove,
                         "Also remove implicitly installed dependencies that are no longer needed");
    remove_cmd->add_flag("--force", remove_options.force,
                         "Ignore reverse dependencies, missing manifests, and base-system guards");
    remove_cmd->add_flag("--dry-run", remove_options.dry_run,
                         "Show what would be removed without changing anything");

    std::string report_plan = "build-plan";
    std::string report_logs = "./logs";
    bool report_all_nodes = false;
    auto *report_cmd = app.add_subcommand(
        "report", "Generate an actual vs. estimated SBU and disk-space report from build logs");
    report_cmd->add_option("-p,--plan", report_plan, "Input build-plan directory");
    report_cmd->add_option("--rootfs", build_opts.rootfs_dir, "Target LFS rootfs directory");
    report_cmd->add_option("--logs", report_logs, "Directory containing build-state.json");
    report_cmd->add_flag("-a,--all", report_all_nodes,
                         "Show all nodes in execution order");

    auto *files_cmd = app.add_subcommand(
        "files", "List installed files recorded for a package");
    std::string files_node_id;
    std::string files_logs = "./logs";
    bool files_json = false;
    files_cmd->add_option("node_id", files_node_id, "Package node identifier")
        ->required();
    std::filesystem::path files_rootfs = "/mnt/lfs";
    files_cmd->add_option("--rootfs", files_rootfs,
                          "Target root filesystem (manifests in var/lib/alfs/manifests)");
    files_cmd->add_option("--logs", files_logs,
                          "Build logs directory with legacy manifests/");
    files_cmd->add_flag("--json", files_json, "Print manifest as JSON");

    auto *owner_cmd = app.add_subcommand(
        "owner", "Find which package manifest owns a rootfs path");
    std::string owner_path;
    std::string owner_logs = "./logs";
    owner_cmd->add_option("path", owner_path, "In-chroot file or directory path")
        ->required();
    std::filesystem::path owner_rootfs = "/mnt/lfs";
    owner_cmd->add_option("--rootfs", owner_rootfs,
                          "Target root filesystem (manifests in var/lib/alfs/manifests)");
    owner_cmd->add_option("--logs", owner_logs,
                          "Build logs directory with legacy manifests/");

    auto *pack_cmd = app.add_subcommand(
        "pack", "Export binary packages from saved package manifests");
    std::string pack_plan = "build-plan";
    std::string pack_logs = "./logs";
    std::string pack_format = "tar.zst";
    std::string pack_out = "./packages";
    pack_cmd->add_option("-p,--plan", pack_plan, "Input build-plan directory");
    pack_cmd->add_option("--rootfs", build_opts.rootfs_dir, "Target LFS rootfs directory");
    pack_cmd->add_option("--logs", pack_logs,
                         "Build logs directory with legacy manifests/");
    pack_cmd->add_option("-f,--format", pack_format,
                         "Binary package format (tar.zst, deb, pacman)")
        ->required();
    pack_cmd->add_option("-o,--out", pack_out, "Output directory for binary packages");

    std::string prefetch_plan_dir = "build-plan";
    std::string prefetch_sources;
    std::string prefetch_cache_dir;
    std::size_t prefetch_jobs = 0;
    bool prefetch_verify_only = false;
    auto *prefetch_cmd = app.add_subcommand(
        "prefetch",
        "Download and checksum-verify every plan source artifact in parallel");
    auto *prefetch_sources_opt = prefetch_cmd->add_option(
        "-s,--sources", prefetch_sources,
        "Directory that receives the source artifacts");
    auto *prefetch_cache_opt = prefetch_cmd->add_option(
        "--cache-dir", prefetch_cache_dir,
        "Optional local source cache checked before downloading");
    prefetch_cmd->add_option("-p,--plan", prefetch_plan_dir, "Input build-plan directory");
    prefetch_cmd->add_option(
        "-c,--config", cfg_path, "Optional configuration for source and mirror defaults");
    prefetch_cmd->add_option("-j,--jobs", prefetch_jobs,
                             "Parallel prefetch workers (1-16, default 4)")
        ->check(CLI::PositiveNumber);
    prefetch_cmd->add_flag("--verify-only", prefetch_verify_only,
                           "Verify local sources and cache without downloading");

    std::string image_plan_path = "build-plan";
    std::string image_rootfs = "/mnt/lfs";
    std::string image_logs = "./logs";
    std::string image_output;
    std::string image_format;
    std::string image_boot;
    std::string image_size;
    std::string image_cmdline;
    std::uint64_t image_esp_size = 0;
    bool image_no_initramfs = false;
    bool image_dry_run = false;
    auto *image_cmd = app.add_subcommand("image", "Create a rootless bootable disk image from a built rootfs");
    image_cmd->add_option("-p,--plan", image_plan_path, "Input build-plan directory");
    image_cmd->add_option("-c,--config", cfg_path, "Optional distro configuration");
    image_cmd->add_option("--rootfs", image_rootfs, "Built target root filesystem");
    image_cmd->add_option("--logs", image_logs, "Build logs and ownership-map directory");
    auto *image_output_option = image_cmd->add_option("-o,--output", image_output, "Output disk image file");
    auto *image_format_option = image_cmd->add_option("-f,--format", image_format, "Image format: raw or qcow2")
        ->check(CLI::IsMember(std::vector<std::string>{"raw", "qcow2"}));
    auto *image_boot_option = image_cmd->add_option("--boot", image_boot, "Boot mode: hybrid, uefi, or bios")
        ->check(CLI::IsMember(std::vector<std::string>{"hybrid", "uefi", "bios"}));
    image_cmd->add_flag("--no-initramfs", image_no_initramfs, "Do not generate an initramfs when none exists");
    image_cmd->add_option("--size", image_size, "Disk size, for example auto, 4G, or 8192M");
    image_cmd->add_option("--esp-size", image_esp_size, "EFI System Partition size in MiB")->check(CLI::PositiveNumber);
    image_cmd->add_option("--cmdline", image_cmdline, "Kernel command line for the generated image");
    image_cmd->add_flag("--dry-run", image_dry_run, "Print the planned image layout without writing files");

    CLI11_PARSE(app, argc, argv);
    build_opts.cascade_rebuild = !no_cascade;

    try
    {
        if (*installed_cmd)
        {
            alfs::runner::InstalledDatabase database =
                alfs::runner::load_installed_database(installed_rootfs);
            if (installed_explicit_only)
            {
                for (auto package = database.packages.begin();
                     package != database.packages.end();)
                {
                    if (!package->second.explicit_install)
                        package = database.packages.erase(package);
                    else
                        ++package;
                }
            }
            if (installed_json)
            {
                std::cout << nlohmann::json(database).dump(2) << '\n';
            }
            else if (database.packages.empty())
            {
                std::cout << "No installed packages are recorded for "
                          << installed_rootfs << ".\n";
            }
            else
            {
                std::cout << std::left
                          << std::setw(34) << "NODE ID"
                          << std::setw(16) << "VERSION"
                          << std::setw(11) << "TYPE"
                          << std::setw(22) << "INSTALLED AT"
                          << "NAME\n";
                std::cout << std::string(100, '-') << '\n';
                for (const auto &[node_id, package] : database.packages)
                {
                    std::cout << std::left
                              << std::setw(34) << node_id
                              << std::setw(16) << package.version
                              << std::setw(11)
                              << (package.explicit_install ? "explicit" : "dep")
                              << std::setw(22) << package.installed_at
                              << package.name << '\n';
                }
            }
        }
        else if (*add_cmd)
        {
            if (add_live)
                build_opts.rootfs_dir = "/";
            build_opts.target_mode =
                alfs::runner::resolve_target_mode(build_opts.rootfs_dir, add_live);
            if (add_live && !build_opts.dry_run)
                alfs::runner::require_live_privileges(::geteuid());
            if (!build_opts.dry_run && !skip_tool_check)
                require_host_tools(add_live);
            if (!alfs::runner::require_existing_system(build_opts.rootfs_dir))
                std::cerr << "[WARN] " << build_opts.rootfs_dir.string()
                          << " has no alfs-next installed database; base-system "
                             "packages are assumed to be present.\n";
            std::optional<alfs::runner::TargetLock> target_lock;
            if (!build_opts.dry_run)
                target_lock.emplace(build_opts.rootfs_dir);
            alfs::core::DistroConfig config =
                alfs::core::DistroConfig::load_from_file(cfg_path);
            alfs::runner::InstalledDatabase database =
                alfs::runner::load_installed_database(build_opts.rootfs_dir);
            const std::string target_profile = database.profile.empty()
                                                   ? config.profile
                                                   : database.profile;
            if (!alfs::core::is_supported_profile(target_profile))
            {
                throw std::runtime_error(
                    "Installed database contains unsupported target profile '" +
                    target_profile + "'.");
            }

            config.selected_packages.clear();
            /// @brief Adds an explicit package ID without duplicating existing roots.
            ///
            /// @param destination Dependency resolver roots.
            /// @param node_id Fully qualified requested package identifier.
            /// @return None.
            /// @throws None.
            const auto append_unique_package =
                [](std::vector<std::string> &destination,
                   const std::string &node_id)
            {
                if (std::find(destination.begin(), destination.end(), node_id) ==
                    destination.end())
                {
                    destination.push_back(node_id);
                }
            };
            for (const auto &[node_id, package] : database.packages)
            {
                if (!package.explicit_install)
                    continue;
                if (package.subpackages.empty())
                    append_unique_package(config.selected_packages, node_id);
                else
                    for (const std::string &member : package.subpackages)
                        append_unique_package(
                            config.selected_packages,
                            node_id + alfs::core::kGroupMemberSeparator + member);
            }
            for (const std::string &package_id : add_packages)
            {
                if (package_id.starts_with("lfs:") ||
                    package_id.starts_with("mlfs:"))
                {
                    throw std::runtime_error(
                        "The add subcommand accepts add-on packages, not base-system nodes: " +
                        package_id);
                }
                append_unique_package(config.selected_packages, package_id);
            }
            bool glfs_selected = false;
            for (const std::string &node_id : config.selected_packages)
            {
                if (node_id.starts_with("glfs:"))
                {
                    glfs_selected = true;
                    break;
                }
            }
            const bool target_uses_mlfs =
                alfs::core::profile_uses_mlfs_base(target_profile);
            if (glfs_selected && !target_uses_mlfs)
            {
                throw std::runtime_error(
                    "GLFS packages require an existing MLFS-based target system.");
            }
            // Keep the glfs profile for GLFS targets so that shared references
            // (cmake, mesa, ...) keep resolving to the GLFS packages installed there.
            config.profile = glfs_selected || target_profile == "glfs"
                                 ? "glfs"
                                 : target_uses_mlfs ? "mlfs" : "lfs";

            const std::vector<alfs::core::PackageNode> all_packages =
                load_configured_packages(config);
            alfs::parser::DependencyResolver resolver;
            resolver.load_cycle_breakers(rules_path);
            const std::filesystem::path effective_optional_flags = optional_flags_path.empty()
                ? std::filesystem::path(rules_path).parent_path() / "optional_flags.toml"
                : std::filesystem::path(optional_flags_path);
            resolver.load_optional_flag_rules(effective_optional_flags);
            alfs::core::BuildPlan plan = resolver.resolve(all_packages, config);
            const std::string host_book =
                target_uses_mlfs ? config.mlfs_dir : config.lfs_dir;
            plan.profile = target_profile;
            plan.host_requirements_book = target_uses_mlfs ? "mlfs" : "lfs";
            plan.host_requirements_script =
                alfs::parser::HostRequirements::extract_script(host_book);
            alfs::parser::BookLoader::extract_bootstrap_setup(
                host_book, config.init_system, plan);
            for (auto &[node_id, node] : plan.nodes)
            {
                (void)node_id;
                if (node.context == alfs::core::ExecContext::HostCrossUser)
                    node.env_preamble = plan.host_cross_env_script;
            }
            config.apply_system_overrides(plan.system);

            std::vector<std::string> packages_to_build;
            std::vector<std::string> packages_to_reinstall;
            for (const std::string &node_id : plan.execution_order)
            {
                const alfs::core::PackageNode &node = plan.nodes.at(node_id);
                const bool is_base_package =
                    node.book == alfs::core::BookSource::LFS ||
                    node.book == alfs::core::BookSource::MLFS;
                if (is_base_package)
                    continue;

                // A partially installed group still needs building when the
                // plan asks for members (or the whole group) it does not have.
                const auto installed = database.packages.find(node_id);
                bool already_installed = installed != database.packages.end();
                if (already_installed && !installed->second.subpackages.empty())
                {
                    const auto &have = installed->second.subpackages;
                    already_installed =
                        !node.selected_subpackages.empty() &&
                        std::all_of(node.selected_subpackages.begin(),
                                    node.selected_subpackages.end(),
                                    [&](const std::string &member)
                                    {
                                        return std::find(have.begin(), have.end(), member) !=
                                               have.end();
                                    });
                }
                if (already_installed && !add_reinstall)
                    continue;
                packages_to_build.push_back(node_id);
                if (already_installed)
                    packages_to_reinstall.push_back(node_id);
            }
            plan.execution_order = packages_to_build;

            for (const std::string &node_id : plan.execution_order)
            {
                const alfs::core::PackageNode &node = plan.nodes.at(node_id);
                std::cout << "[ADD] " << node_id << " ("
                          << alfs::runner::infer_node_version(node) << ")\n";
            }

            build_opts.log_dir = add_logs;
            build_opts.jobs = add_jobs_override > 0
                                  ? add_jobs_override
                                  : config.jobs;
            if (add_test_level_option->count() == 0)
                build_opts.test_level = config.test_level;
            build_opts.run_tests = build_opts.test_level != "none";
            build_opts.del_la_files =
                config.del_la_files || build_opts.del_la_files;
            build_opts.strip_binaries =
                config.strip_binaries || build_opts.strip_binaries;
            build_opts.track_files =
                config.track_files && !add_no_track_files;
            build_opts.tracking_method = alfs::runner::parse_tracking_method(
                add_track_method_option->count() > 0 ? track_method : config.track_method);
            build_opts.package_format = alfs::runner::parse_package_format(
                add_package_format_option->count() > 0
                    ? add_package_format
                    : config.package_format);
            build_opts.package_dir = add_package_dir.empty()
                                         ? config.package_dir
                                         : add_package_dir;
            if (add_cache_dir_option->count() == 0)
                build_opts.cache_dir = config.cache_dir;
            build_opts.source_cache_dir = config.source_cache_dir;
            build_opts.mirrors = config.mirrors;
            build_opts.resume = true;
            build_opts.save_temp_system = false;
            // require_existing_system() guaranteed an installed system above.
            build_opts.skip_setup = true;
            build_opts.no_export = add_no_export || add_output_option->count() == 0;
            build_opts.explicit_install_packages = add_packages;
            build_opts.reinstall_packages = std::move(packages_to_reinstall);

            alfs::runner::Executor executor(build_opts);
            if (!executor.execute_plan(plan))
                return 1;

            if (!build_opts.dry_run)
            {
                alfs::runner::InstalledDatabase updated_database =
                    alfs::runner::load_installed_database(build_opts.rootfs_dir);
                bool explicit_flags_changed = false;
                for (const std::string &requested_id : add_packages)
                {
                    const std::size_t member_separator = requested_id.find(
                        alfs::core::kGroupMemberSeparator, requested_id.find(':') + 1);
                    const std::string package_id = requested_id.substr(0, member_separator);
                    const auto package = updated_database.packages.find(package_id);
                    if (package != updated_database.packages.end() &&
                        !package->second.explicit_install)
                    {
                        package->second.explicit_install = true;
                        explicit_flags_changed = true;
                    }
                }
                if (explicit_flags_changed)
                {
                    updated_database.distro_name = plan.distro_name;
                    updated_database.profile = plan.profile;
                    updated_database.target_arch = plan.target_arch;
                    updated_database.init_system = plan.init_system;
                    alfs::runner::save_installed_database(
                        build_opts.rootfs_dir, updated_database);
                }
            }
        }
        else if (*remove_cmd)
        {
            if (remove_live)
                remove_rootfs = "/";
            (void)alfs::runner::resolve_target_mode(remove_rootfs, remove_live);
            if (remove_live && !remove_options.dry_run)
                alfs::runner::require_live_privileges(::geteuid());
            std::optional<alfs::runner::TargetLock> target_lock;
            if (!remove_options.dry_run)
                target_lock.emplace(remove_rootfs);
            remove_options.rootfs_dir = remove_rootfs;
            remove_options.log_dir = remove_logs;
            const alfs::runner::InstalledDatabase database =
                alfs::runner::load_installed_database(remove_rootfs);
            const alfs::runner::RemovalPlan removal =
                alfs::runner::plan_package_removal(
                    database, remove_packages, remove_options);
            for (const std::string &warning : removal.warnings)
                std::cerr << "[WARN] " << warning << '\n';
            for (const auto &[target, dependents] : removal.blockers)
            {
                std::cerr << "[WARN] --force: " << target << " is still needed by";
                for (const std::string &dependent : dependents)
                    std::cerr << ' ' << dependent;
                std::cerr << '\n';
            }
            for (const std::string &node_id : removal.cascaded)
                std::cout << "[DEPENDENT] " << node_id << " will be removed too\n";
            for (const std::string &node_id : removal.orphans)
                std::cout << "[ORPHAN]    " << node_id << " is no longer needed\n";
            const alfs::runner::RemovalResult removed =
                alfs::runner::execute_package_removal(removal, remove_options);
            std::cout << (remove_options.dry_run ? "Would remove " : "Removed ")
                      << removed.removed.size() << " package(s)";
            if (!remove_options.dry_run)
                std::cout << " and " << removed.entries_removed << " filesystem entries";
            std::cout << ".\n";
            if (!remove_options.dry_run && !removed.removed.empty())
                std::cout << "Run ldconfig inside the target system to refresh "
                             "the shared-library cache.\n";
        }
        else if (*doctor_cmd)
        {
            alfs::runner::HostCheckOptions options;
            options.rootless = !doctor_live;
            options.functional = !doctor_no_probe;
            if (doctor_all)
                options.features = {alfs::runner::ToolFeature::Core,
                                    alfs::runner::ToolFeature::Overlay,
                                    alfs::runner::ToolFeature::Fetch,
                                    alfs::runner::ToolFeature::Image,
                                    alfs::runner::ToolFeature::Live};
            else if (!doctor_features.empty())
            {
                options.features.clear();
                for (const std::string &feature : doctor_features)
                    options.features.insert(alfs::runner::parse_tool_feature(feature));
            }
            if (doctor_live)
                options.features.insert(alfs::runner::ToolFeature::Live);
            const auto results = alfs::runner::run_host_checks(options);
            std::cout << alfs::runner::format_host_checks(results);
            return alfs::runner::host_checks_passed(results) ? 0 : 1;
        }
        else if (*check_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            run_host_check(check_book == "lfs" ? "LFS" : "MLFS",
                           check_book == "lfs" ? cfg.lfs_dir : cfg.mlfs_dir);
        }
        else if (*fetch_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
            {
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            }
            alfs::parser::BookFetcher::sync_all(cfg, update_books);
        }
        else if (*menu_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
            {
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            }
            if (fetch_books)
            {
                alfs::parser::BookFetcher::sync_all(cfg, false);
            }
            alfs::parser::BookFetcher::validate_repositories(cfg);
            std::vector<alfs::core::PackageNode> all_pkgs;
            for (auto [dir, src] : {
                     std::pair{cfg.lfs_dir, alfs::core::BookSource::LFS},
                     std::pair{cfg.mlfs_dir, alfs::core::BookSource::MLFS},
                     std::pair{cfg.blfs_dir, alfs::core::BookSource::BLFS},
                     std::pair{cfg.glfs_dir, alfs::core::BookSource::GLFS},
                     std::pair{cfg.slfs_dir, alfs::core::BookSource::SLFS}})
            {
                auto loader = alfs::parser::make_book_loader(
                    src, cfg.init_system, cfg.paper_size);
                auto loaded = loader->load_book_directory(dir);
                all_pkgs.insert(all_pkgs.end(), loaded.begin(), loaded.end());
            }
            if (!cfg.custom_file.empty())
            {
                auto custom_pkgs =
                    alfs::parser::BookLoader::load_custom_packages(cfg.custom_file);
                all_pkgs.insert(
                    all_pkgs.end(), custom_pkgs.begin(), custom_pkgs.end());
            }
            if (alfs::tui::ConfigMenu::run(cfg, all_pkgs))
            {
                cfg.save_to_file(cfg_path);
                std::cout << "Saved configuration to " << cfg_path << "\n";
            }
        }
        else if (*plan_cmd)
        {
            auto cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            if (fetch_books)
            {
                alfs::parser::BookFetcher::sync_all(cfg, false);
            }
            alfs::parser::BookFetcher::validate_repositories(cfg);
            const bool use_mlfs_base = alfs::core::profile_uses_mlfs_base(cfg.profile);
            const std::string host_book = use_mlfs_base ? cfg.mlfs_dir : cfg.lfs_dir;
            const std::string host_book_name = use_mlfs_base ? "MLFS" : "LFS";
            std::vector<alfs::core::PackageNode> all_pkgs;
            for (auto [dir, src] : {
                     std::pair{cfg.lfs_dir, alfs::core::BookSource::LFS},
                     std::pair{cfg.mlfs_dir, alfs::core::BookSource::MLFS},
                     std::pair{cfg.blfs_dir, alfs::core::BookSource::BLFS},
                     std::pair{cfg.glfs_dir, alfs::core::BookSource::GLFS},
                     std::pair{cfg.slfs_dir, alfs::core::BookSource::SLFS}})
            {
                auto loader = alfs::parser::make_book_loader(
                    src, cfg.init_system, cfg.paper_size);
                auto loaded = loader->load_book_directory(dir);
                all_pkgs.insert(all_pkgs.end(), loaded.begin(), loaded.end());
            }
            if (!cfg.custom_file.empty())
            {
                auto custom_pkgs =
                    alfs::parser::BookLoader::load_custom_packages(cfg.custom_file);
                all_pkgs.insert(
                    all_pkgs.end(), custom_pkgs.begin(), custom_pkgs.end());
            }
            alfs::parser::DependencyResolver resolver;
            resolver.load_cycle_breakers(rules_path);
            const std::filesystem::path effective_optional_flags = optional_flags_path.empty()
                ? std::filesystem::path(rules_path).parent_path() / "optional_flags.toml"
                : std::filesystem::path(optional_flags_path);
            resolver.load_optional_flag_rules(effective_optional_flags);
            auto plan = resolver.resolve(all_pkgs, cfg);
            plan.system.hostname = cfg.hostname;
            plan.system.timezone = cfg.timezone;
            plan.system.locale = cfg.locale;
            plan.system.keymap = cfg.keymap;
            plan.system.paper_size =
                cfg.paper_size.empty() ? "A4" : cfg.paper_size;
            plan.system.kernel_config = cfg.kernel_config;
            plan.system.root_device = cfg.root_device;
            plan.system.root_fstype = cfg.root_fstype;
            plan.system.network_device = cfg.network_device;
            plan.system.ip_address = cfg.ip_address;
            plan.system.gateway = cfg.gateway;
            plan.system.dns_server = cfg.dns_server;
            plan.system.domain_name = cfg.domain_name;
            plan.host_requirements_book = use_mlfs_base ? "mlfs" : "lfs";
            plan.host_requirements_script =
                alfs::parser::HostRequirements::extract_script(host_book);
            alfs::parser::BookLoader::extract_bootstrap_setup(
                host_book, cfg.init_system, plan);
            for (auto &[node_id, node] : plan.nodes)
            {
                (void)node_id;
                if (node.context == alfs::core::ExecContext::HostCrossUser)
                    node.env_preamble = plan.host_cross_env_script;
            }
            for (const auto &repo : alfs::parser::BookFetcher::default_repos(cfg))
            {
                if (std::filesystem::exists(std::filesystem::path(repo.target_dir) / ".git"))
                {
                    std::string key = repo.name;
                    std::transform(key.begin(), key.end(), key.begin(),
                                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    plan.book_revisions[key] = alfs::parser::BookFetcher::current_revision(repo);
                }
            }
            alfs::core::save_build_plan(plan, plan_out);
            std::ostringstream estimated_sbu;
            estimated_sbu << std::fixed << std::setprecision(1)
                          << plan.total_estimated_sbu();
            std::cout << "Generated " << plan_out << " with "
                      << plan.execution_order.size() << " build steps (estimated "
                      << estimated_sbu.str() << " SBU, "
                      << format_disk_estimate(plan.total_estimated_disk_mb())
                      << " disk).\n";
            for (const auto &warning : plan.warnings)
                std::cerr << "[WARN] " << warning << "\n";
        }
        else if (*build_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
            {
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
                build_opts.jobs = jobs_override > 0 ? jobs_override : cfg.jobs;
                build_opts.explicit_install_packages = cfg.selected_packages;
                if (build_test_level_option->count() == 0 &&
                    !build_tests_shorthand)
                {
                    build_opts.test_level = cfg.test_level;
                }
                build_opts.del_la_files =
                    cfg.del_la_files || build_opts.del_la_files;
                build_opts.strip_binaries =
                    cfg.strip_binaries || build_opts.strip_binaries;
                build_opts.save_temp_system =
                    cfg.save_temp_system || build_opts.save_temp_system;
                if (temp_system_output_option->count() == 0)
                {
                    build_opts.temp_system_output = cfg.temp_system_output;
                }
                build_opts.track_files = cfg.track_files && !no_track_files;
                build_opts.tracking_method = alfs::runner::parse_tracking_method(
                    track_method_option->count() > 0 ? track_method : cfg.track_method);
                const std::string effective_pkg_fmt =
                    pkg_format_opt->count() > 0 ? build_pkg_format
                                                : cfg.package_format;
                build_opts.package_format =
                    alfs::runner::parse_package_format(effective_pkg_fmt);
                build_opts.package_dir =
                    pkg_dir_opt->count() > 0 ? build_pkg_dir : cfg.package_dir;
                const auto optimization = cfg.effective_optimization_flags();
                build_opts.cflags = optimization.cflags;
                build_opts.cxxflags = optimization.cxxflags;
                build_opts.ldflags = optimization.ldflags;
                build_opts.rustflags = optimization.rustflags;
                if (cache_dir_option->count() == 0)
                {
                    build_opts.cache_dir = cfg.cache_dir;
                }
                build_opts.source_cache_dir = cfg.source_cache_dir;
                build_opts.mirrors = cfg.mirrors;
            }
            else
            {
                if (jobs_override > 0)
                    build_opts.jobs = jobs_override;
                build_opts.track_files = !no_track_files;
                if (track_method_option->count() > 0)
                    build_opts.tracking_method =
                        alfs::runner::parse_tracking_method(track_method);
                if (pkg_format_opt->count() > 0)
                    build_opts.package_format =
                        alfs::runner::parse_package_format(build_pkg_format);
                if (pkg_dir_opt->count() > 0)
                    build_opts.package_dir = build_pkg_dir;
            }
            if (build_tests_shorthand)
            {
                build_opts.test_level = "all";
            }
            build_opts.run_tests = build_opts.test_level != "none";
            // A full build always creates a staged tree, never the running system.
            build_opts.target_mode =
                alfs::runner::resolve_target_mode(build_opts.rootfs_dir, false);
            if (!build_opts.dry_run && !skip_tool_check)
                require_host_tools(false);
            std::optional<alfs::runner::TargetLock> target_lock;
            if (!build_opts.dry_run)
                target_lock.emplace(build_opts.rootfs_dir);
            auto plan = alfs::core::load_build_plan(plan_in);
            cfg.apply_system_overrides(plan.system);
            alfs::runner::Executor exec(build_opts);
            return exec.execute_plan(plan) ? 0 : 1;
        }
        else if (*image_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            const auto plan = alfs::core::load_build_plan(image_plan_path);
            alfs::runner::ImageBuildOptions image_options;
            (void)alfs::runner::resolve_target_mode(image_rootfs, false);
            image_options.rootfs_dir = image_rootfs;
            image_options.sources_dir = std::filesystem::path(image_rootfs) / "sources";
            image_options.log_dir = image_logs;
            image_options.output_file = image_output_option->count() > 0
                                            ? std::filesystem::path(image_output)
                                            : std::filesystem::path(cfg.image_output);
            image_options.format = alfs::runner::parse_image_format(
                image_format_option->count() > 0 ? image_format : cfg.image_format);
            image_options.format_explicit = image_format_option->count() > 0;
            image_options.boot_mode = alfs::runner::parse_boot_mode(
                image_boot_option->count() > 0 ? image_boot : cfg.image_boot_mode);
            image_options.generate_initramfs = cfg.image_generate_initramfs && !image_no_initramfs;
            image_options.disk_size = image_size.empty() ? cfg.image_size : image_size;
            image_options.esp_size_mb = image_esp_size == 0 ? cfg.image_esp_size_mb : image_esp_size;
            image_options.kernel_cmdline = image_cmdline.empty() ? cfg.image_kernel_cmdline : image_cmdline;
            image_options.target_arch = plan.target_arch.empty() ? cfg.target_arch : plan.target_arch;
            image_options.root_fstype = cfg.root_fstype;
            image_options.dry_run = image_dry_run;
            alfs::runner::ImageBuilder{}.build(plan, image_options);
        }
        else if (*status_cmd)
        {
            if (std::filesystem::exists(cfg_path))
            {
                const auto cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
                if (status_test_level_option->count() == 0 &&
                    !status_tests_shorthand)
                {
                    build_opts.test_level = cfg.test_level;
                }
                const auto optimization = cfg.effective_optimization_flags();
                build_opts.cflags = optimization.cflags;
                build_opts.cxxflags = optimization.cxxflags;
                build_opts.ldflags = optimization.ldflags;
                build_opts.rustflags = optimization.rustflags;
            }
            if (status_tests_shorthand)
            {
                build_opts.test_level = "all";
            }
            build_opts.run_tests = build_opts.test_level != "none";
            build_opts.log_dir = status_logs;
            const auto plan = alfs::core::load_build_plan(status_plan);
            const auto report = alfs::runner::inspect_build_status(plan, build_opts);
            std::cout << alfs::runner::format_build_status(report, status_verbose);
        }
        else if (*report_cmd)
        {
            build_opts.log_dir = report_logs;
            const auto plan = alfs::core::load_build_plan(report_plan);
            const auto report =
                alfs::runner::generate_build_report(plan, build_opts);
            std::cout << alfs::runner::format_build_report(
                report, report_all_nodes);
        }
        else if (*files_cmd)
        {
            std::optional<alfs::runner::PackageManifest> found_manifest;
            {
                auto manifests = alfs::runner::load_package_manifests(
                    files_rootfs, std::filesystem::path(files_logs));
                if (const auto found = manifests.find(files_node_id);
                    found != manifests.end())
                    found_manifest = std::move(found->second.second);
            }
            if (!found_manifest)
                throw std::runtime_error(
                    "No manifest found for package: " + files_node_id);

            if (files_json)
            {
                const nlohmann::json json_doc = *found_manifest;
                std::cout << json_doc.dump(2) << '\n';
            }
            else
            {
                std::cout << "Package: " << found_manifest->node_id << " ("
                          << found_manifest->files.size() << " entries)\n";
                for (const auto &tracked : found_manifest->files)
                {
                    const char type_char =
                        tracked.type == "dir"       ? 'd'
                        : tracked.type == "symlink" ? 'l'
                                                    : 'f';
                    std::cout << type_char << ' '
                              << std::oct << std::setw(4) << std::setfill('0')
                              << tracked.mode << std::dec << ' '
                              << tracked.uid << ':' << tracked.gid << ' '
                              << std::setw(10) << std::setfill(' ')
                              << tracked.size << ' ' << tracked.path;
                    if (tracked.type == "symlink")
                        std::cout << " -> " << tracked.symlink_target;
                    std::cout << '\n';
                }
            }
        }
        else if (*owner_cmd)
        {
            std::string normalized = owner_path;
            if (normalized.empty() || normalized.front() != '/')
                normalized = "/" + normalized;
            while (normalized.size() > 1 && normalized.back() == '/')
                normalized.pop_back();

            bool any_owner = false;
            for (const auto &[node_id, entry] : alfs::runner::load_package_manifests(
                     owner_rootfs, std::filesystem::path(owner_logs)))
            {
                for (const auto &tracked : entry.second.files)
                {
                    if (tracked.path == normalized)
                    {
                        std::cout << node_id << ": " << tracked.path << " ("
                                  << tracked.type << ")\n";
                        any_owner = true;
                    }
                }
            }
            if (!any_owner)
            {
                std::cout << "No package manifest owns: " << normalized << '\n';
                return 1;
            }
        }
        else if (*prefetch_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);

            alfs::runner::PrefetchOptions prefetch_options;
            if (prefetch_sources_opt->count() > 0)
                prefetch_options.sources_dir = prefetch_sources;
            prefetch_options.source_cache_dir =
                prefetch_cache_opt->count() > 0
                    ? std::filesystem::path(prefetch_cache_dir)
                    : std::filesystem::path(cfg.source_cache_dir);
            prefetch_options.mirrors = cfg.mirrors;
            prefetch_options.verify_only = prefetch_verify_only;
            prefetch_options.quiet = false;
            if (prefetch_jobs > 0)
                prefetch_options.parallel_jobs = prefetch_jobs;

            const auto plan = alfs::core::load_build_plan(prefetch_plan_dir);
            const alfs::runner::SourcePrefetcher prefetcher(prefetch_options);
            const alfs::runner::PrefetchSummary summary =
                prefetcher.prefetch_plan(plan);
            print_prefetch_summary(summary, summary.failed_artifacts);
            if (summary.failed > 0)
            {
                throw std::runtime_error(
                    std::to_string(summary.failed) +
                    " source artifact(s) could not be prefetched.");
            }
        }
        else if (*pack_cmd)
        {
            const alfs::runner::PackageFormat fmt =
                alfs::runner::parse_package_format(pack_format);
            if (fmt == alfs::runner::PackageFormat::None)
                throw std::runtime_error(
                    "pack --format must be tar.zst, deb, or pacman");

            const auto plan = alfs::core::load_build_plan(pack_plan);
            alfs::runner::PackageExportOptions pkg_opts;
            pkg_opts.format = fmt;
            pkg_opts.output_dir = pack_out;
            pkg_opts.target_arch = plan.target_arch;
            pkg_opts.distro_name = plan.distro_name;

            const auto manifests = alfs::runner::load_package_manifests(
                build_opts.rootfs_dir, std::filesystem::path(pack_logs));
            for (const std::string &node_id : plan.execution_order)
            {
                const auto node_it = plan.nodes.find(node_id);
                if (node_it == plan.nodes.end())
                    continue;
                const auto stored = manifests.find(node_id);
                if (stored == manifests.end())
                    continue;
                const auto &manifest = stored->second.second;
                if (manifest.files.empty())
                    continue;
                const auto out_path = alfs::runner::export_binary_package(
                    node_it->second, manifest, build_opts.rootfs_dir, pkg_opts);
                std::cout << "[PKG]   Exported "
                          << out_path.filename().string() << '\n';
            }
        }
    }
    catch (const std::exception &ex)
    {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
