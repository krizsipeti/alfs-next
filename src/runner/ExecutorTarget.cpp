#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/AccountSetup.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/FirmwareRefs.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/KernelFirmware.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/OwnershipMap.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Describes the configured accounts for the build output.
/// @param accounts Settings.
/// @return Such as `the root password and 2 user(s)`.
/// @throws None.
std::string describe_accounts(const core::AccountSettings &accounts)
{
    std::string text = accounts.root_password_hash.empty() ? "" : "the root password";
    if (!accounts.users.empty())
    {
        text += (text.empty() ? "" : " and ") + std::to_string(accounts.users.size()) + " user(s)";
    }
    return text;
}

/// @brief Finds the kernel `.config` that names the firmware to stage.
///
/// @param configured_kernel Configured host `.config`, if any.
/// @param primary_archive Kernel source archive, if any.
/// @param sources_dir Host sources directory holding the extracted tree.
/// @return Configured file, else the extracted tree's `.config` when present.
/// @throws None.
std::optional<std::filesystem::path>
kernel_firmware_config_path(const std::optional<std::filesystem::path> &configured_kernel,
                            const core::SourceArtifact *primary_archive,
                            const std::filesystem::path &sources_dir)
{
    if (configured_kernel)
    {
        return configured_kernel;
    }
    if (primary_archive == nullptr)
    {
        return std::nullopt;
    }
    std::filesystem::path candidate =
        sources_dir / archive_stem(primary_archive->filename) / ".config";
    std::error_code candidate_error;
    if (std::filesystem::is_regular_file(candidate, candidate_error) && !candidate_error)
    {
        return candidate;
    }
    return std::nullopt;
}

/// @brief Gives a staged rootfs its own ownership map and says when an earlier build's map
/// moved into it or stays behind.
///
/// @details Runs before the checkpoint is written, which then names this rootfs: the
/// checkpoint of the logs directory still tells whose map `<logs>/ownership-map.tsv` is.
///
/// @param opts Build options: the rootfs and the logs directory.
/// @throws std::runtime_error If the map cannot be created or moved (see
///     ensure_ownership_map()).
void adopt_ownership_map(const BuildOptions &opts)
{
    const std::filesystem::path map = opts.rootfs_dir / kOwnershipMapPath;
    const std::filesystem::path legacy = opts.log_dir / kLegacyOwnershipMapName;
    switch (ensure_ownership_map(opts.rootfs_dir, opts.log_dir))
    {
    case OwnershipMapAdoption::Moved:
        std::cout << "[OWNERS] Moved " << legacy.string() << " to " << map.string() << '\n';
        break;
    case OwnershipMapAdoption::CreatedBesideLegacy:
        std::cout << "[OWNERS] " << map.string() << " records the owners of this build; "
                  << legacy.string() << " is another build's and is not read\n";
        break;
    case OwnershipMapAdoption::Present:
    case OwnershipMapAdoption::Created:
        break;
    }
}
} // namespace

/// @brief Runs the plan's host requirements script unless it already passed.
/// @return False when the host does not meet the requirements.
/// @throws std::runtime_error If the script cannot be started.
bool Executor::PlanRun::check_host_requirements()
{
    if (opts_.skip_setup)
    {
        std::cout << "[SKIP] Initial setup for existing target system\n";
        return true;
    }
    if (progress_.host_requirements_passed)
    {
        std::cout << "[SKIP]  Host requirements check already passed\n";
        return true;
    }
    std::cout << "[CHECK] Running " << plan_.host_requirements_book
              << " host requirements script\n";
    // The script comes from the plan: it may only look at the host, read-only.
    const auto result = alfs::parser::HostRequirements::run_script(plan_.host_requirements_script,
                                                                   bubblewrap_program_path());
    std::cout << result.output;
    if (!result.passed)
    {
        std::cerr << "[ERROR] Host requirements check failed; build cannot continue\n";
        return false;
    }
    progress_.host_requirements_passed = true;
    return true;
}

/// @brief Creates the build directories, gives a staged rootfs its ownership map, and runs
/// the Chapter 4 directory setup.
/// @return False when a bootstrap command fails.
/// @throws std::runtime_error If a directory or the checkpoint cannot be written.
bool Executor::PlanRun::prepare_target()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup)
        {
            for (const std::string &command : plan_.bootstrap_layout_commands)
            {
                std::cout << "[DRY-RUN BOOTSTRAP] " << command << "\n";
            }
        }
        return true;
    }
    std::filesystem::create_directories(opts_.rootfs_dir);
    std::filesystem::create_directories(opts_.sources_dir);
    std::filesystem::create_directories(opts_.log_dir);
    std::filesystem::create_directories(opts_.log_dir / "packages");
    if (!opts_.cache_dir.empty())
    {
        std::filesystem::create_directories(opts_.cache_dir);
    }
    if (opts_.target_mode != TargetMode::Live)
    {
        adopt_ownership_map(opts_);
    }
    save_progress();
    if (progress_.bootstrap_completed)
    {
        return true;
    }

    if (chmod(opts_.sources_dir.c_str(), S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX) != 0)
    {
        throw std::runtime_error("Unable to set writable sticky permissions on " +
                                 opts_.sources_dir.string() + ": " + core::errno_text(errno));
    }
    for (const std::string &command : plan_.bootstrap_layout_commands)
    {
        std::cout << "[BOOTSTRAP] " << command << "\n";
        const int rc = jail_.run_in_context(core::ExecContext::HostCrossUser, command, {},
                                            opts_.rootfs_dir, plan_.host_cross_env_script);
        if (rc != 0)
        {
            std::cerr << "[ERROR] Chapter 4 directory setup failed with exit code " << rc << "\n";
            return false;
        }
    }
    progress_.bootstrap_completed = true;
    save_progress();
    return true;
}

/// @brief Runs the Chapter 7 chroot setup and the optional temporary-system snapshot once.
/// @return False when a chroot setup command fails.
/// @throws std::runtime_error If the checkpoint or snapshot cannot be written.
bool Executor::PlanRun::prepare_chroot_stage()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup && !dry_run_chroot_setup_logged_)
        {
            for (const std::string &command : plan_.chroot_setup_commands)
            {
                std::cout << "[DRY-RUN CHROOT-SETUP] " << command << "\n";
            }
            dry_run_chroot_setup_logged_ = true;
        }
    }
    else if (!progress_.chroot_setup_completed)
    {
        // The setup commands write to the terminal directly.
        const BuildProgress::Pause pause(progress_display_ ? &*progress_display_ : nullptr);
        for (const std::string &command : plan_.chroot_setup_commands)
        {
            const int rc = jail_.run_in_context(core::ExecContext::ChrootRoot, command, {},
                                                std::filesystem::path("/"));
            if (rc != 0)
            {
                std::cerr << "[ERROR] Chapter 7 chroot setup failed with exit code " << rc << "\n";
                return false;
            }
        }
        progress_.chroot_setup_completed = true;
        save_progress();
    }

    if (!opts_.save_temp_system || progress_.temp_system_saved)
    {
        return true;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SNAPSHOT] Saving temporary system archive to "
                  << opts_.temp_system_output << '\n';
        progress_.temp_system_saved = true;
        return true;
    }
    std::cout << "[SNAPSHOT] Saving temporary system archive to " << opts_.temp_system_output
              << "...\n";
    detail::export_rootfs(plan_, opts_.rootfs_dir, opts_.temp_system_output, opts_.log_dir);
    progress_.temp_system_saved = true;
    save_progress();
    return true;
}

/// @brief Writes the Chapter 9-10 system configuration before the kernel builds.
/// @throws std::runtime_error If a configuration file cannot be written.
void Executor::PlanRun::prepare_system_configuration()
{
    const nlohmann::json inputs = system_configuration_inputs(plan_);
    if (progress_.system_config_completed)
    {
        require_current_system_configuration(progress_.system_config_inputs, inputs);
        return;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SYSTEM-CONFIG] Prepare Chapter 9-10 files in " << opts_.rootfs_dir
                  << "\n";
        return;
    }
    detail::write_system_configuration(opts_.rootfs_dir, plan_);
    progress_.system_config_inputs = inputs;
    progress_.system_config_completed = true;
    save_progress();
}

/// @brief Creates or updates the configured accounts once their settings change.
///
/// @details The users pass runs before the first package after the base system (shadow
/// is installed by then), so book commands that name `<username>` find the user; the
/// final pass runs after the package loop and adds the sudo rules and the groups later
/// packages created. Each pass keeps its settings hash in the checkpoint: `--resume`
/// skips a pass while the settings are unchanged and applies it again otherwise.
/// @param pass Which pass to run.
/// @return False when the account script fails.
/// @throws std::runtime_error If the password file or the checkpoint cannot be written.
bool Executor::PlanRun::apply_accounts(AccountPass pass)
{
    const std::string hash = account_settings_hash(opts_.accounts);
    std::string &applied =
        pass == AccountPass::Users ? progress_.accounts_users_hash : progress_.accounts_hash;
    const std::string label = pass == AccountPass::Users ? "users" : "accounts";
    if (hash.empty() || hash == applied)
    {
        if (!hash.empty())
        {
            std::cout << "[SKIP]  The " << label << " pass was already applied\n";
        }
        return true;
    }
    const std::filesystem::path chroot_file = std::filesystem::path("/") / kAccountPasswordFile;
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN ACCOUNTS] Apply " << describe_accounts(opts_.accounts)
                  << (pass == AccountPass::Users ? " without sudo rules" : "")
                  << " in ChrootRoot; hashes go through " << chroot_file.string() << "\n";
        return true;
    }
    std::cout << "[ACCOUNTS] Applying " << describe_accounts(opts_.accounts)
              << (pass == AccountPass::Users ? " (sudo rules after the last package)" : "") << "\n";
    if (!run_account_script(account_setup_script(opts_.accounts, chroot_file.string(), pass)))
    {
        return false;
    }
    applied = hash;
    save_progress();
    return true;
}

/// @brief Runs the users pass once, before the first node after the base system.
/// @param node Node about to build.
/// @return False when the users pass failed.
/// @throws std::runtime_error If the password file or the checkpoint cannot be written.
bool Executor::PlanRun::users_pass_before(const core::PackageNode &node)
{
    if (users_pass_checked_ || node.book == core::BookSource::LFS ||
        node.book == core::BookSource::MLFS)
    {
        return true;
    }
    users_pass_checked_ = true;
    return apply_accounts(AccountPass::Users);
}

/// @brief Runs an account script in the chroot with the password file in place.
/// @param script Script from account_setup_script().
/// @return False when the script fails.
/// @throws std::runtime_error If the password file cannot be written or the sandbox fails.
bool Executor::PlanRun::run_account_script(const std::string &script)
{
    const std::filesystem::path host_file = opts_.rootfs_dir / kAccountPasswordFile;
    const std::filesystem::path log_file = opts_.log_dir / "accounts.log";
    const std::string lines = account_password_lines(opts_.accounts);
    int rc = -1;
    try
    {
        // Inside the try: whatever fails, the file with the hashes is removed.
        if (!lines.empty())
        {
            write_account_password_file(host_file, lines);
        }
        // Verbose: the script's output goes to the terminal directly.
        const BuildProgress::Pause pause(progress_display_ ? &*progress_display_ : nullptr);
        rc = jail_.run_in_context(core::ExecContext::ChrootRoot, script, {},
                                  std::filesystem::path("/"), "", log_file, true);
    }
    catch (...)
    {
        std::error_code ignored;
        std::filesystem::remove(host_file, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(host_file, ignored);
    if (rc != 0)
    {
        std::cerr << "[ERROR] Account setup failed with exit code " << rc << "; see "
                  << log_file.string() << "\n";
        return false;
    }
    return true;
}

/// @brief Stages the firmware files the kernel configuration builds in.
/// @param run Kernel node state.
/// @param dry_run Whether to only print what would be staged.
/// @throws std::runtime_error If the firmware cannot be found or copied.
void Executor::PlanRun::stage_kernel_firmware(const NodeRun &run, bool dry_run) const
{
    const auto config_path =
        kernel_firmware_config_path(configured_kernel_, run.primary_archive, opts_.sources_dir);
    if (!config_path)
    {
        return;
    }
    const ExtraFirmwareConfig firmware_config = parse_extra_firmware_config(*config_path);
    FirmwareStagingOptions firmware_options;
    firmware_options.rootfs_dir = opts_.rootfs_dir;
    firmware_options.source_cache_dir = opts_.source_cache_dir;
    firmware_options.firmware = opts_.firmware;
    firmware_options.offline = opts_.offline;
    if (!dry_run)
    {
        // Look up only the repositories the configured files come from.
        std::vector<FirmwareRepo> repos;
        const auto needs = [&](bool intel)
        {
            return std::ranges::any_of(firmware_config.entries, [intel](const std::string &entry)
                                       { return entry.starts_with("intel-ucode/") == intel; });
        };
        if (needs(false))
            repos.push_back(FirmwareRepo::LinuxFirmware);
        if (needs(true))
            repos.push_back(FirmwareRepo::IntelMicrocode);
        firmware_options.firmware = resolve_firmware_settings(
            opts_.firmware, repos, opts_.source_cache_dir, {}, opts_.offline);
    }
    firmware_options.dry_run = dry_run;
    firmware_options.downloader = [this](const std::string &url,
                                         const std::filesystem::path &part_path,
                                         std::string_view file_name)
    {
        HttpDownloadOptions download;
        download.connect_timeout_seconds = opts_.download_timeout;
        download.retries = opts_.download_retries;
        download.content_name = std::string(file_name);
        download.should_stop = []
        {
            return build_stop_requested();
        };
        return http_download(url, part_path, download);
    };
    ensure_kernel_firmware(firmware_config, firmware_options);
}

} // namespace alfs::runner
