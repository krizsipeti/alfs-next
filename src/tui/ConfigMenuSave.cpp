#include "alfs/core/ArchRules.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/KernelVersion.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{

/// @brief Validates and copies the edited UI values into the configuration.
///
/// @return True when the current settings are valid and saved in memory;
///         otherwise the error banner shows the first problem.
/// @throws None.
bool ConfigMenu::Session::save_configuration()
{
    detail::ParsedNumbers numbers;
    if (!validate_build_settings(numbers.esp_size_mb) ||
        !validate_selection_settings(numbers.jobs) || !validate_target_cpu() ||
        !validate_system_settings(numbers) || !validate_account_settings())
    {
        return false;
    }
    apply_settings(numbers);
    config_error_.clear();
    saved_ = true;
    return true;
}

/// @brief Copies the menu's edits into the configuration before a command reads it.
///
/// @details Runs the same checks as Save, but leaves the menu open and does not
/// mark it saved.
/// @return The first invalid setting, or nothing.
/// @throws None.
std::optional<std::string> ConfigMenu::Session::apply_edits_for_command()
{
    const bool saved = saved_;
    const bool applied = save_configuration();
    saved_ = saved;
    if (!applied)
    {
        return "Fix the settings first: " + config_error_;
    }
    return std::nullopt;
}

/// @brief Writes the applied configuration to the menu's `distro.toml` for a command.
/// @return An error message, or nothing when the file was written.
/// @throws None.
std::optional<std::string> ConfigMenu::Session::save_config_for_command()
{
    if (config_path_.empty())
    {
        return "the menu was started without a configuration path";
    }
    try
    {
        config_.save_to_file(config_path_);
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return std::nullopt;
}

/// @brief Reloads every book tab and the revision lists after `fetch` changed the checkouts,
///        or `custom-add`/`custom-update` changed the custom packages and their lock.
///
/// @details With an all-books loader, the packages of every tab (base book,
/// BLFS, GLFS, SLFS, custom) are replaced; the selection is kept, since it is
/// stored by node ID. When that loader fails (or there is none), only the base
/// book is reloaded and the error is shown in the base tab's header.
/// @throws None.
void ConfigMenu::Session::books_fetched()
{
    revision_status_ready_.fill(false);
    custom_info_.reset();
    if (!load_all_books_)
    {
        reload_base_book(true);
        return;
    }
    try
    {
        std::vector<core::PackageNode> loaded = load_all_books_(book_probe_config());
        available_packages_ = std::move(loaded);
        base_book_error_.clear();
        browser_.reload_packages(selected_base_book());
    }
    catch (const std::exception &error)
    {
        reload_base_book(true);
        base_book_error_ = "reloading the books failed: " + std::string(error.what());
    }
}

/// @brief Moves a choice selector of the settings to a value.
/// @param values Stored values of the choices.
/// @param display_values Labels of the choices.
/// @param label Setting name in the selector row.
/// @param value Value to select.
/// @param selected Receives the choice index.
/// @param row_text Receives the selector row.
/// @return False when @p value is not a choice.
/// @throws None.
bool ConfigMenu::Session::set_choice_value(const std::vector<std::string> &values,
                                           const std::vector<std::string> &display_values,
                                           std::string_view label, const std::string &value,
                                           int &selected, std::string &row_text)
{
    const auto found = std::ranges::find(values, value);
    if (found == values.end())
    {
        return false;
    }
    selected = static_cast<int>(found - values.begin());
    row_text =
        detail::format_selector_row(label, display_values[static_cast<std::size_t>(selected)]);
    return true;
}

/// @brief Stores one option value of the Commands tab in the setting it defaults from.
/// @details Edits the settings page's own field, so the next validation and save keep it.
/// @param key `OptionSpec::config_key` (see `core::config_setting_label`).
/// @param value Option value text.
/// @return False for a key that is not a writable setting or a value that is not a choice.
/// @throws None.
bool ConfigMenu::Session::set_command_setting(const std::string &key, const std::string &value)
{
    const std::map<std::string_view, std::string *> text_fields = {
        {core::kJobsKey, &jobs_text_},
        {core::kSourceCacheKey, &source_cache_dir_},
        {core::kPackageDirKey, &package_dir_},
        {"image.output", &image_output_},
        {"image.size", &image_size_},
        {"image.esp_size_mb", &image_esp_size_text_},
        {"image.kernel_cmdline", &image_kernel_cmdline_}};
    if (const auto field = text_fields.find(key); field != text_fields.end())
    {
        *field->second = value;
        return true;
    }
    if (key == core::kTestLevelKey &&
        set_choice_value(test_level_values_, test_level_labels_, "Package test level", value,
                         selected_test_level_, test_level_selector_text_))
    {
        config_.test_level = value;
        return true;
    }
    if (key == core::kPackageFormatKey &&
        set_choice_value(package_formats_, package_formats_, "Binary package format", value,
                         selected_package_format_, package_format_selector_text_))
    {
        config_.package_format = value;
        return true;
    }
    if (key == core::kTrackMethodKey &&
        set_choice_value(track_methods_, track_methods_, "File tracking method", value,
                         selected_track_method_, track_method_selector_text_))
    {
        config_.track_method = value;
        return true;
    }
    if (key == "image.format")
    {
        return set_choice_value(image_formats_, image_formats_, "Image format", value,
                                image_format_index_, image_format_selector_text_);
    }
    return key == "image.boot_mode" &&
           set_choice_value(image_boot_modes_, image_boot_modes_, "Boot mode", value,
                            image_boot_mode_index_, image_boot_selector_text_);
}

/// @brief Saves option values of the Commands tab as `distro.toml` settings.
/// @details The values go into the settings page, which is then validated, applied, and
/// written to the menu's `distro.toml` as when a command asks to save first.
/// @param settings `config_key` and value pairs.
/// @return An error message, or nothing when the file was written.
/// @throws None.
std::optional<std::string> ConfigMenu::Session::save_command_defaults(
    const std::vector<std::pair<std::string, std::string>> &settings)
{
    for (const auto &[key, value] : settings)
    {
        if (!set_command_setting(key, value))
        {
            std::string error = "cannot store ";
            error.append(value).append(" as ").append(key);
            return error;
        }
    }
    if (std::optional<std::string> error = apply_edits_for_command())
    {
        return error;
    }
    return save_config_for_command();
}

void ConfigMenu::Session::set_all_books_loader(BaseBookLoader load_all_books)
{
    load_all_books_ = std::move(load_all_books);
}

/// @brief Checks the test level, snapshot path, and disk image settings.
///
/// @details Also derives `run_tests` from a valid test level, even when a
/// later check fails.
///
/// @param esp_size_mb Receives the parsed ESP size.
/// @return False with `config_error_` set when a value is invalid.
/// @throws None.
bool ConfigMenu::Session::validate_build_settings(std::uint64_t &esp_size_mb)
{
    if (config_.test_level != "none" && config_.test_level != "critical" &&
        config_.test_level != "all")
    {
        config_error_ = "Package test level must be none, critical, or all.";
        return false;
    }
    config_.run_tests = config_.test_level != "none";
    if (temp_system_output_.empty() || package_dir_.empty())
    {
        config_error_ = "Snapshot archive and package output paths must not be empty.";
        return false;
    }
    const char *esp_end = image_esp_size_text_.data() + image_esp_size_text_.size();
    const auto esp_parse = std::from_chars(image_esp_size_text_.data(), esp_end, esp_size_mb);
    if (esp_parse.ec != std::errc{} || esp_parse.ptr != esp_end || esp_size_mb < 33)
    {
        config_error_ = "ESP size must be a whole number of at least 33 MiB (FAT32 minimum).";
        return false;
    }
    if (image_format_index_ < 0 ||
        std::cmp_greater_equal(image_format_index_, image_formats_.size()) ||
        image_boot_mode_index_ < 0 ||
        std::cmp_greater_equal(image_boot_mode_index_, image_boot_modes_.size()))
    {
        config_error_ = "Disk image format or boot mode selection is invalid.";
        return false;
    }
    if (image_kernel_cmdline_.find_first_of("\r\n") != std::string::npos ||
        image_kernel_cmdline_.find('\0') != std::string::npos)
    {
        config_error_ = "Kernel command line must not contain newline or NUL characters.";
        return false;
    }
    if (image_output_.empty() || image_size_.empty())
    {
        config_error_ = "Disk image output path and size must not be empty.";
        return false;
    }
    if (paper_size_ != "A4" && paper_size_ != "letter")
    {
        config_error_ = "Paper size must be either A4 or letter.";
        return false;
    }
    return true;
}

/// @brief Checks the packaging, tracking, MTA, optimization, and job settings.
///
/// @param jobs Receives the parsed job count.
/// @return False with `config_error_` set when a value is invalid.
/// @throws None.
bool ConfigMenu::Session::validate_selection_settings(int &jobs)
{
    if (config_.package_format != "none" && config_.package_format != "tar.zst" &&
        config_.package_format != "deb" && config_.package_format != "pacman")
    {
        config_error_ = "Package format must be none, tar.zst, deb, or pacman.";
        return false;
    }
    if (std::ranges::find(track_methods_, config_.track_method) == track_methods_.end())
    {
        config_error_ = "File tracking method must be auto, overlay, or snapshot.";
        return false;
    }
    if (config_.package_format != "none" && !config_.track_files)
    {
        config_error_ =
            "Binary package export requires 'Track installed files per package' to be enabled.";
        return false;
    }
    if (selected_mta_ < 0 || std::cmp_greater_equal(selected_mta_, mta_values_.size()))
    {
        config_error_ = "MTA selection is invalid.";
        return false;
    }
    if (selected_optimization_preset_ < 0 ||
        std::cmp_greater_equal(selected_optimization_preset_, optimization_preset_values_.size()))
    {
        config_error_ = "Optimization preset selection is invalid.";
        return false;
    }
    const std::array<std::string_view, 4> optimization_values = {
        optimization_cflags_, optimization_cxxflags_, optimization_ldflags_,
        optimization_rustflags_};
    if (std::ranges::any_of(optimization_values,
                            [](std::string_view value)
                            {
                                return value.find_first_of("\r\n") != std::string_view::npos ||
                                       value.find('\0') != std::string_view::npos;
                            }))
    {
        config_error_ = "Optimization flags must not contain newline or NUL characters.";
        return false;
    }
    const char *jobs_end = jobs_text_.data() + jobs_text_.size();
    const auto parsed_jobs = std::from_chars(jobs_text_.data(), jobs_end, jobs);
    if (parsed_jobs.ec != std::errc{} || parsed_jobs.ptr != jobs_end || jobs < 1)
    {
        config_error_ = "Jobs must be a positive whole number.";
        return false;
    }
    return true;
}

/// @brief Names the profile the edited base system and book focus make.
///
/// @return Profile such as `blfs-mlfs`.
/// @throws None.
std::string ConfigMenu::Session::edited_profile() const
{
    return compose_profile(base_system_values_[static_cast<std::size_t>(selected_base_system_)],
                           book_focus_values_[static_cast<std::size_t>(selected_book_focus_)]);
}

/// @brief Checks the target architecture and CPU against the profile, the presets, and the
///        optimization preset.
///
/// @details The same combinations `plan` and `build` refuse: a 32-bit architecture on the
/// MLFS base (core::target_arch_problem()), unreadable user preset files, an unknown CPU,
/// an architecture it does not run, and `native` with a target CPU.
///
/// @return False with `config_error_` set when the combination is invalid.
/// @throws None.
bool ConfigMenu::Session::validate_target_cpu()
{
    if (std::string problem = core::target_arch_problem(edited_profile(), target_arch_);
        !problem.empty())
    {
        if (problem.ends_with('.'))
            problem.pop_back();
        config_error_ = problem + " (Settings -> Profile & Books).";
        return false;
    }
    if (!cpu_presets_.error.empty())
    {
        config_error_ =
            "CPU preset files: " + cpu_presets_.error + " (Settings -> Profile & Books).";
        return false;
    }
    if (target_cpu_.empty())
        return true;
    const core::CpuPreset *cpu = cpu_presets_.catalog.find(target_cpu_);
    if (cpu == nullptr)
    {
        config_error_ = "Target CPU '" + target_cpu_ +
                        "' is not a known CPU preset (Settings -> Profile & Books).";
        return false;
    }
    if (!cpu->supports_arch(target_arch_))
    {
        config_error_ = "Target CPU " + cpu->id + " does not run target architecture " +
                        target_arch_ + " (Settings -> Profile & Books).";
        return false;
    }
    if (selected_optimization_preset() == "native")
    {
        config_error_ = "The native optimization preset builds for this host's processor; with "
                        "a target CPU choose safe, aggressive, or custom (Settings -> Build & "
                        "Optimization).";
        return false;
    }
    return true;
}

/// @brief Checks the download limits, console settings, and locale set.
///
/// @param numbers Receives the download limits and console log level.
/// @return False with `config_error_` set when a value is invalid.
/// @throws None.
bool ConfigMenu::Session::validate_system_settings(detail::ParsedNumbers &numbers)
{
    const auto parse = [](const std::string &text, int &value, int low, int high)
    {
        const char *end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end && value >= low && value <= high;
    };
    if (!core::is_valid_kernel_request(kernel_version_) ||
        (kernel_headers_ != "same" && kernel_headers_ != "book"))
    {
        config_error_ = "Kernel version must be book, latest, latest-lts, or X.Y[.Z].";
        return false;
    }
    if (!parse(download_retries_text_, numbers.download_retries, 0, 20))
    {
        config_error_ = "Download retries must be a whole number from 0 to 20.";
        return false;
    }
    if (!parse(memory_reserve_text_, numbers.memory_reserve_mb, 0, 1048576))
    {
        config_error_ = "Memory reserve must be a whole number of MiB from 0 to 1048576.";
        return false;
    }
    if (config_.build_tree_placement == "disk" && build_tree_dir_.empty())
    {
        config_error_ = "Build tree placement 'fast disk' needs a fast disk directory.";
        return false;
    }
    if (!parse(download_timeout_text_, numbers.download_timeout, 1, 600))
    {
        config_error_ = "Download timeout must be a whole number of seconds from 1 to 600.";
        return false;
    }
    if (!parse(console_loglevel_text_.empty() ? std::string("0") : console_loglevel_text_,
               numbers.console_loglevel, 0, 8))
    {
        config_error_ = "Console log level must be 1 to 8, or 0 for the kernel default.";
        return false;
    }
    if (std::ranges::any_of(console_font_,
                            [](unsigned char ch)
                            {
                                return !std::isalnum(ch) && ch != '.' && ch != '_' && ch != '-' &&
                                       ch != '+' && ch != '/';
                            }))
    {
        config_error_ = "Console font may contain only letters, digits, and . _ - + /.";
        return false;
    }
    if (selected_locale_set_ < 0 ||
        std::cmp_greater_equal(selected_locale_set_, locale_set_values_.size()))
    {
        config_error_ = "Locale set selection is invalid.";
        return false;
    }
    if (selected_network_mode_ < 0 ||
        std::cmp_greater_equal(selected_network_mode_, network_modes_.size()))
    {
        config_error_ = "Network configuration selection is invalid.";
        return false;
    }
    if (network_modes_[static_cast<std::size_t>(selected_network_mode_)] == "static" &&
        ip_address_.empty())
    {
        config_error_ = "Static network configuration needs an IP address (Settings -> Network).";
        return false;
    }
    return true;
}

/// @brief Copies every validated value into the configuration.
///
/// @param numbers Parsed numeric settings.
/// @throws None.
void ConfigMenu::Session::apply_settings(const detail::ParsedNumbers &numbers)
{
    const int jobs = numbers.jobs;
    const std::uint64_t esp_size_mb = numbers.esp_size_mb;
    config_.name = distro_name_;
    config_.target_arch = target_arch_;
    config_.target_cpu = target_cpu_;
    config_.cpu_preset_paths = detail::split_comma_list(cpu_preset_paths_text_);
    config_.custom_file = custom_file_;
    config_.blfs_overlay = detail::split_comma_list(blfs_overlay_text_);
    config_.lfs_revision = book_revisions_[0];
    config_.mlfs_revision = book_revisions_[1];
    config_.blfs_revision = book_revisions_[2];
    config_.glfs_revision = book_revisions_[3];
    config_.slfs_revision = book_revisions_[4];
    config_.jobs = jobs;
    config_.cache_dir = cache_dir_;
    config_.source_cache_dir = source_cache_dir_;
    config_.build_tree_dir = build_tree_dir_;
    config_.download_retries = numbers.download_retries;
    config_.memory_reserve_mb = numbers.memory_reserve_mb;
    config_.download_timeout = numbers.download_timeout;
    config_.keep_build_trees = detail::split_comma_list(keep_build_trees_text_);
    config_.package_dir = package_dir_;
    config_.temp_system_output = temp_system_output_;
    config_.image_output = image_output_;
    config_.image_format = image_formats_[static_cast<std::size_t>(image_format_index_)];
    config_.image_boot_mode = image_boot_modes_[static_cast<std::size_t>(image_boot_mode_index_)];
    config_.image_size = image_size_;
    config_.image_esp_size_mb = esp_size_mb;
    config_.image_generate_initramfs = image_generate_initramfs_;
    config_.image_kernel_cmdline = image_kernel_cmdline_;
    config_.optimize_preset =
        optimization_preset_values_[static_cast<std::size_t>(selected_optimization_preset_)];
    config_.cflags = optimization_cflags_;
    config_.cxxflags = optimization_cxxflags_;
    config_.ldflags = optimization_ldflags_;
    config_.rustflags = optimization_rustflags_;
    config_.mta = mta_values_[static_cast<std::size_t>(selected_mta_)];
    apply_system_settings(numbers);
    apply_account_settings();
    apply_placeholder_settings();
    config_.init_system = init_systems_[static_cast<std::size_t>(selected_init_system_)];
    config_.profile =
        compose_profile(base_system_values_[static_cast<std::size_t>(selected_base_system_)],
                        book_focus_values_[static_cast<std::size_t>(selected_book_focus_)]);
    config_.selected_packages.assign(browser_.selected_set.begin(), browser_.selected_set.end());
    std::ranges::sort(config_.selected_packages);
}

/// @brief Copies the validated `[system]` values and marks them as configured.
///
/// @param numbers Parsed console log level.
/// @throws None.
void ConfigMenu::Session::apply_system_settings(const detail::ParsedNumbers &numbers)
{
    config_.hostname = hostname_;
    config_.timezone = timezone_;
    config_.locale = locale_;
    config_.keymap = keymap_;
    config_.locale_set = locale_set_values_[static_cast<std::size_t>(selected_locale_set_)];
    config_.console_font = console_font_;
    config_.console_loglevel = numbers.console_loglevel;
    config_.fstab_file = fstab_file_;
    config_.secondary_dns_server = secondary_dns_server_;
    config_.paper_size = paper_size_;
    config_.kernel_config = kernel_config_;
    config_.kernel_version = kernel_version_;
    config_.kernel_headers = kernel_headers_;
    config_.firmware.revision = firmware_revision_;
    config_.firmware.intel_microcode_revision = intel_microcode_revision_;
    config_.root_device = root_device_;
    config_.root_fstype = root_fstype_;
    config_.network_mode = network_modes_[static_cast<std::size_t>(selected_network_mode_)];
    config_.network_mode_configured = true;
    config_.network_device = network_device_;
    config_.ip_address = ip_address_;
    config_.gateway = gateway_;
    config_.dns_server = dns_server_;
    config_.domain_name = domain_name_;
    config_.network_device_configured = true;
    config_.ip_address_configured = true;
    config_.gateway_configured = true;
    config_.dns_server_configured = true;
    config_.secondary_dns_server_configured = true;
    config_.console_font_configured = true;
    config_.console_loglevel_configured = true;
    config_.fstab_file_configured = true;
    config_.domain_name_configured = true;
}

/// @brief Stores the edited book placeholder values in `[replaceables]`.
///
/// @details Runs after apply_system_settings(), so a value equal to the
/// default of the saved `[system]` values is not written.
///
/// @throws None.
void ConfigMenu::Session::apply_placeholder_settings()
{
    for (const std::string &key : placeholder_edited_)
    {
        store_placeholder_value(config_, placeholder_rules_, key, placeholder_books_.at(key),
                                placeholder_values_[key]);
    }
}

/// @brief Saves and leaves the loop, or keeps editing when a value is invalid.
///
/// @throws None.
void ConfigMenu::Session::save_and_exit()
{
    if (save_configuration())
    {
        screen_.ExitLoopClosure()();
    }
}

/// @brief Validates the settings and writes them to the menu's `distro.toml`, staying open.
///
/// @details Ctrl+S. On success a green banner shows where the file was written;
/// a validation or write error shows in the red banner instead. The package
/// selection is saved too, as with F10.
/// @throws None.
void ConfigMenu::Session::save_without_exit()
{
    notice_.clear();
    if (!save_configuration())
    {
        return;
    }
    if (const std::optional<std::string> error = save_config_for_command())
    {
        config_error_ = "Cannot save: " + *error;
        return;
    }
    notice_ = "Saved to " + config_path_;
}

/// @brief Leaves the loop without saving.
///
/// @throws None.
void ConfigMenu::Session::cancel_and_exit()
{
    saved_ = false;
    screen_.ExitLoopClosure()();
}
} // namespace alfs::tui
