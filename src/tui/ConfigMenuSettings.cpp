#include "alfs/core/KernelVersion.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Presets of a DNS server row.
/// @return Common public DNS servers.
/// @throws None.
std::vector<ValueChoice> dns_choices()
{
    return {{"1.1.1.1", "Cloudflare"}, {"9.9.9.9", "Quad9"}, {"8.8.8.8", "Google"}};
}
} // namespace

/// @brief Creates the `[books]` revision rows of the Profile & Books page and the picker's filter.
///
/// @details Enter on a row opens the revision picker (ConfigMenuRevision.cpp).
///
/// @throws None.
void ConfigMenu::Session::build_book_revision_controls()
{
    for (std::size_t index = 0; index < book_revision_rows_.size(); ++index)
    {
        book_revision_rows_.at(index) = make_revision_row(index);
    }
    InputOption option = mc_input_option();
    option.multiline = false;
    revision_filter_input_ = Input(&revision_list_.filter, "name, hash, or subject", option);
}

/// @brief Creates the identity and locale rows.
///
/// @throws None.
void ConfigMenu::Session::build_system_controls()
{
    name_row_ = make_value_setting({.label = "Distribution name",
                                    .title = "DISTRIBUTION NAME",
                                    .value = &distro_name_,
                                    .hint = "Shown in /etc/os-release and /etc/lsb-release."});
    hostname_row_ = make_value_setting({.label = "Hostname",
                                        .title = "HOSTNAME",
                                        .value = &hostname_,
                                        .hint = "Written to /etc/hostname and /etc/hosts.",
                                        .validate = characters_validator(".-", "The hostname")});
    timezone_row_ = make_value_setting(
        {.label = "Timezone",
         .title = "SELECT TIMEZONE",
         .value = &timezone_,
         .choices = with_host_value({{"UTC", "Coordinated Universal Time"},
                                     {"Europe/Budapest", "Hungary"},
                                     {"Europe/London", "United Kingdom"},
                                     {"Europe/Berlin", "Germany"},
                                     {"America/New_York", "US Eastern"},
                                     {"America/Los_Angeles", "US Pacific"},
                                     {"Asia/Tokyo", "Japan"}},
                                    host_timezone()),
         .hint = "A zoneinfo name such as Europe/Budapest (see /usr/share/zoneinfo).",
         .validate = characters_validator("/_-+", "The timezone")});
    locale_row_ =
        make_value_setting({.label = "Locale",
                            .title = "SELECT LOCALE",
                            .value = &locale_,
                            .choices = with_host_value({{"C.UTF-8", "Language-neutral UTF-8"},
                                                        {"en_US.UTF-8", "English (United States)"},
                                                        {"en_GB.UTF-8", "English (United Kingdom)"},
                                                        {"de_DE.UTF-8", "German"},
                                                        {"fr_FR.UTF-8", "French"},
                                                        {"hu_HU.UTF-8", "Hungarian"}},
                                                       host_locale()),
                            .hint = "LANG value such as hu_HU.UTF-8, written to /etc/locale.conf.",
                            .validate = characters_validator("_.@-", "The locale")});
    make_choice_selector("SELECT LOCALE SET", "Glibc locales", locale_set_values_,
                         locale_set_labels_, locale_set_descriptions_, selected_locale_set_,
                         locale_set_selector_text_, {}, locale_set_selector_);
    paper_size_row_ = make_value_setting({.label = "Paper size",
                                          .title = "SELECT PAPER SIZE",
                                          .value = &paper_size_,
                                          .choices = {{"A4", "ISO A4"}, {"letter", "US Letter"}},
                                          .allow_custom = false});
}

/// @brief Creates the console keymap, font, and log level rows.
///
/// @throws None.
void ConfigMenu::Session::build_console_controls()
{
    keymap_row_ = make_value_setting({.label = "Console keymap",
                                      .title = "SELECT CONSOLE KEYMAP",
                                      .value = &keymap_,
                                      .choices = {{"us", "US English"},
                                                  {"uk", "United Kingdom"},
                                                  {"de-latin1", "German"},
                                                  {"fr", "French"},
                                                  {"hu", "Hungarian"}},
                                      .hint = "A kbd keymap name (see /usr/share/keymaps).",
                                      .validate = characters_validator("_.-", "The keymap")});
    console_font_row_ =
        make_value_setting({.label = "Console font",
                            .title = "SELECT CONSOLE FONT",
                            .value = &console_font_,
                            .empty_text = "kernel default",
                            .empty_description = "Keep the kernel's built-in font",
                            .choices = {{"Lat2-Terminus16", "Latin-2, Terminus 8x16"},
                                        {"LatGrkCyr-8x16", "Latin, Greek, and Cyrillic"},
                                        {"eurlatgr", "European Latin and Greek"},
                                        {"lat2-16", "Latin-2 8x16"}},
                            .hint = "A kbd console font name (see /usr/share/consolefonts).",
                            .validate = characters_validator("._-+/", "The console font")});
    console_loglevel_row_ =
        make_value_setting({.label = "Console log level",
                            .title = "SELECT CONSOLE LOG LEVEL",
                            .value = &console_loglevel_text_,
                            .empty_text = "kernel default",
                            .empty_description = "Keep the kernel's console log level",
                            .choices = {{"1", "Emergencies only"},
                                        {"3", "Errors and worse"},
                                        {"4", "Warnings and worse"},
                                        {"5", "Notices and worse"},
                                        {"7", "Everything but debug messages"},
                                        {"8", "Everything"}},
                            .allow_custom = false});
}

/// @brief Creates the network mode selector and its address rows.
///
/// @throws None.
void ConfigMenu::Session::build_network_controls()
{
    make_choice_selector("SELECT NETWORK CONFIGURATION", "Network", network_modes_,
                         network_mode_labels_, network_mode_descriptions_, selected_network_mode_,
                         network_mode_selector_text_, {}, network_mode_selector_);
    network_device_row_ = make_value_setting(
        {.label = "Network device",
         .title = "NETWORK DEVICE",
         .value = &network_device_,
         .empty_text = "automatic",
         .empty_description = "systemd: every wired interface; SysV: eth0",
         .choices = {{"eth0", "Classic interface name"},
                     {"enp0s3", "VirtualBox / QEMU e1000"},
                     {"enp1s0", "First PCIe network card"}},
         .hint = "Interface name such as enp3s0 (see ip link on the target hardware).",
         .validate = characters_validator("_.:-", "The device name")});
    ip_address_row_ = make_value_setting(
        {.label = "IP address",
         .title = "STATIC IP ADDRESS",
         .value = &ip_address_,
         .hint = "Address with prefix length, such as 192.168.1.10/24 (/24 when omitted).",
         .validate = characters_validator(".:/", "The IP address")});
    gateway_row_ = make_value_setting({.label = "Gateway",
                                       .title = "DEFAULT GATEWAY",
                                       .value = &gateway_,
                                       .empty_text = "none",
                                       .hint = "Router address, such as 192.168.1.1.",
                                       .validate = characters_validator(".:", "The gateway")});
    dns_server_row_ =
        make_value_setting({.label = "DNS server",
                            .title = "PRIMARY DNS SERVER",
                            .value = &dns_server_,
                            .empty_text = "none",
                            .empty_description = "No DNS server",
                            .choices = dns_choices(),
                            .validate = characters_validator(".:", "The DNS server")});
    secondary_dns_server_row_ =
        make_value_setting({.label = "Secondary DNS",
                            .title = "SECONDARY DNS SERVER",
                            .value = &secondary_dns_server_,
                            .empty_text = "none",
                            .empty_description = "No second DNS server",
                            .choices = dns_choices(),
                            .validate = characters_validator(".:", "The DNS server")});
    domain_name_row_ = make_value_setting({.label = "Domain name",
                                           .title = "DNS DOMAIN",
                                           .value = &domain_name_,
                                           .empty_text = "none",
                                           .hint = "Search domain, such as localdomain.",
                                           .validate = characters_validator(".-", "The domain")});
}

/// @brief Creates the kernel configuration and root filesystem rows.
///
/// @throws None.
void ConfigMenu::Session::build_kernel_controls()
{
    kernel_config_row_ = make_value_setting(
        {.label = "Kernel .config",
         .title = "KERNEL CONFIGURATION FILE",
         .value = &kernel_config_,
         .empty_text = "none: make defconfig",
         .hint = "Host path of a kernel .config; it is copied and updated with olddefconfig."});
    kernel_version_row_ = make_value_setting(
        {.label = "Kernel version",
         .title = "SELECT KERNEL VERSION",
         .value = &kernel_version_,
         .choices = {{"book", "The book's kernel"},
                     {"latest", "Newest stable kernel.org release, resolved by fetch"},
                     {"latest-lts", "Newest longterm kernel.org release, resolved by fetch"}},
         .hint = "Kernel version such as 6.18 or 6.18.2.",
         .validate =
             [](std::string_view value)
         {
             return core::is_valid_kernel_request(value)
                        ? std::string()
                        : std::string("Use book, latest, latest-lts, or a version such as 6.18.2.");
         },
         .status = [this] { return kernel_lock_status(); }});
    kernel_headers_row_ = make_value_setting(
        {.label = "Linux API headers",
         .title = "SELECT LINUX API HEADERS VERSION",
         .value = &kernel_headers_,
         .choices = {{"same", "Same version as the kernel"}, {"book", "The book's version"}},
         .allow_custom = false});
    firmware_revision_row_ = make_firmware_row(runner::FirmwareRepo::LinuxFirmware);
    intel_microcode_row_ = make_firmware_row(runner::FirmwareRepo::IntelMicrocode);
    root_device_row_ = make_value_setting(
        {.label = "Root device",
         .title = "SELECT ROOT DEVICE",
         .value = &root_device_,
         .choices = {{"/dev/sda2", "Second partition of the first SATA/SCSI disk"},
                     {"/dev/nvme0n1p2", "Second partition of the first NVMe disk"},
                     {"/dev/vda2", "Second partition of the first virtio disk"}},
         .hint = "Device, or UUID=... / PARTUUID=..., mounted as / in /etc/fstab."});
    root_fstype_row_ = make_value_setting({.label = "Root filesystem type",
                                           .title = "SELECT ROOT FILESYSTEM TYPE",
                                           .value = &root_fstype_,
                                           .choices = {{"ext4", "Fourth extended filesystem"},
                                                       {"xfs", "XFS"},
                                                       {"btrfs", "Btrfs"},
                                                       {"f2fs", "Flash-friendly filesystem"}},
                                           .validate = characters_validator("_-", "The type")});
    fstab_file_row_ = make_value_setting(
        {.label = "Custom fstab file",
         .title = "CUSTOM FSTAB FILE",
         .value = &fstab_file_,
         .empty_text = "none: generated",
         .hint = "Host file installed as /etc/fstab instead of the generated one."});
}

/// @brief Returns the base book's kernel version, read once per book directory.
///
/// @return `linux-version` from the book's `.ent` files; empty when unknown.
/// @throws None.
const std::string &ConfigMenu::Session::book_kernel_version()
{
    const std::string &directory =
        selected_base_book() == core::BookSource::MLFS ? config_.mlfs_dir : config_.lfs_dir;
    if (directory != book_kernel_directory_)
    {
        book_kernel_directory_ = directory;
        try
        {
            book_kernel_version_ = parser::book_entity_value(directory, "linux-version");
        }
        catch (const std::exception &)
        {
            book_kernel_version_.clear();
        }
    }
    return book_kernel_version_;
}

/// @brief Describes what the kernel version row resolves to.
///
/// @return The locked version, or why there is none yet.
/// @throws None.
std::string ConfigMenu::Session::kernel_lock_status() const
{
    if (kernel_version_ == "book" || !core::is_valid_kernel_request(kernel_version_))
        return {};
    core::DistroConfig probe;
    probe.config_dir = config_.config_dir;
    probe.kernel_version = kernel_version_;
    try
    {
        if (const std::optional<core::KernelLock> lock = core::matching_kernel_lock(probe))
            return "locked: " + lock->version;
    }
    catch (const std::exception &)
    {
        return "lock file unreadable";
    }
    return "resolved by the next fetch";
}

/// @brief Creates the dependency toggles, the job and test rows, and the kept build trees.
///
/// @throws None.
void ConfigMenu::Session::build_build_controls()
{
    auto recommended_option = mc_checkbox_option();
    /// @brief Rebuilds package rows after the recommendation setting changes.
    recommended_option.on_change = [this]
    {
        browser_.set_include_recommended(config_.include_recommended);
    };
    toggle_rec_ = Checkbox("Include Recommended Dependencies", &config_.include_recommended,
                           recommended_option);
    auto optional_option = mc_checkbox_option();
    /// @brief Rebuilds package rows after the optional-dependency setting changes.
    optional_option.on_change = [this]
    {
        browser_.set_include_optional(config_.include_optional);
    };
    toggle_opt_ =
        Checkbox("Include Optional Dependencies", &config_.include_optional, optional_option);
    const unsigned host_threads = std::max(1U, std::thread::hardware_concurrency());
    jobs_row_ = make_value_setting(
        {.label = "Parallel jobs",
         .title = "PARALLEL JOBS",
         .value = &jobs_text_,
         .choices = {{std::to_string(host_threads), "Every host thread"},
                     {std::to_string(std::max(1U, host_threads / 2)), "Half of the host threads"},
                     {"1", "One job (easiest to debug)"}},
         .validate = number_validator(1, 1024, "Parallel jobs")});
    toggle_adaptive_jobs_ =
        Checkbox("Fit each package's jobs in memory", &config_.adaptive_jobs, mc_checkbox_option());
    memory_reserve_row_ =
        make_value_setting({.label = "Memory reserve (MiB)",
                            .title = "MEMORY KEPT FREE",
                            .value = &memory_reserve_text_,
                            .choices = {{"1024", "Small desktop or headless host"},
                                        {"2048", "Default"},
                                        {"4096", "Desktop with a browser open"}},
                            .validate = number_validator(0, 1048576, "The memory reserve")});
    /// @brief Stores the canonical test-level value selected by the user.
    make_choice_selector(
        "SELECT PACKAGE TEST LEVEL", "Package test level", test_level_values_, test_level_labels_,
        test_level_descriptions_, selected_test_level_, test_level_selector_text_,
        [this](int selected)
        { config_.test_level = test_level_values_[static_cast<std::size_t>(selected)]; },
        test_level_selector_);
    make_choice_selector(
        "SELECT BUILD TREE PLACEMENT", "Build tree placement", build_tree_values_,
        build_tree_labels_, build_tree_descriptions_, selected_build_tree_,
        build_tree_selector_text_, [this](int selected)
        { config_.build_tree_placement = build_tree_values_[static_cast<std::size_t>(selected)]; },
        build_tree_selector_);
    build_tree_dir_row_ = make_value_setting(
        {.label = "Fast disk directory",
         .title = "FAST DISK FOR BUILD TREES",
         .value = &build_tree_dir_,
         .empty_text = "none",
         .empty_description = "No fast disk: build in RAM or in sources",
         .hint = "Host directory on an SSD or NVMe disk, outside the target rootfs."});
    keep_build_trees_row_ = make_value_setting(
        {.label = "Keep build trees",
         .title = "KEEP BUILD TREES",
         .value = &keep_build_trees_text_,
         .empty_text = "none",
         .empty_description = "Delete every source tree after its build",
         .choices = {{"linux", "Keep the compiled kernel for out-of-tree modules"}},
         .hint = "Package names or node IDs, separated by commas; kept under /usr/src."});
}

/// @brief Creates the file tracking, cleanup, packaging, and snapshot controls.
///
/// @throws None.
void ConfigMenu::Session::build_output_controls()
{
    toggle_del_la_files_ = Checkbox("Delete .la libtool files after chroot builds",
                                    &config_.del_la_files, mc_checkbox_option());
    toggle_strip_binaries_ = Checkbox("Strip debug symbols from binaries and libraries",
                                      &config_.strip_binaries, mc_checkbox_option());
    toggle_save_temp_system_ = Checkbox("Save temporary system snapshot after Chapter 7 setup",
                                        &config_.save_temp_system, mc_checkbox_option());
    toggle_track_files_ =
        Checkbox("Track installed files per package", &config_.track_files, mc_checkbox_option());
    /// @brief Stores the selected binary-package export format.
    make_choice_selector(
        "SELECT BINARY PACKAGE FORMAT", "Binary package format", package_formats_, package_formats_,
        package_format_descriptions_, selected_package_format_, package_format_selector_text_,
        [this](int selected)
        { config_.package_format = package_formats_[static_cast<std::size_t>(selected)]; },
        package_format_selector_);
    /// @brief Stores the selected installed-file tracking method.
    make_choice_selector(
        "SELECT FILE TRACKING METHOD", "File tracking method", track_methods_, track_methods_,
        track_method_descriptions_, selected_track_method_, track_method_selector_text_,
        [this](int selected)
        { config_.track_method = track_methods_[static_cast<std::size_t>(selected)]; },
        track_method_selector_);
    package_dir_row_ = make_value_setting({.label = "Package output dir",
                                           .title = "PACKAGE OUTPUT DIRECTORY",
                                           .value = &package_dir_,
                                           .hint = "Host directory for the binary packages."});
    temp_system_output_row_ =
        make_value_setting({.label = "Snapshot archive",
                            .title = "TEMPORARY SYSTEM SNAPSHOT",
                            .value = &temp_system_output_,
                            .hint = "Host path of the Chapter 7 rootfs archive (.tar.zst)."});
}

/// @brief Creates the source cache and download rows.
///
/// @throws None.
void ConfigMenu::Session::build_source_controls()
{
    cache_dir_row_ = make_value_setting(
        {.label = "Source cache dir",
         .title = "SOURCE CACHE DIRECTORY",
         .value = &cache_dir_,
         .empty_text = "none",
         .hint = "Host directory keeping verified downloads for later clean builds."});
    source_cache_dir_row_ = make_value_setting(
        {.label = "Prefetched sources",
         .title = "PREFETCHED SOURCE DIRECTORY",
         .value = &source_cache_dir_,
         .empty_text = "none",
         .hint = "Host directory of prefetched sources, checked before any download."});
    download_retries_row_ =
        make_value_setting({.label = "Download retries",
                            .title = "DOWNLOAD RETRIES",
                            .value = &download_retries_text_,
                            .choices = {{"0", "Fail on the first error"},
                                        {"2", "Two extra attempts"},
                                        {"4", "Four extra attempts (default)"},
                                        {"8", "Eight extra attempts (slow mirrors)"}},
                            .validate = number_validator(0, 20, "Download retries")});
    download_timeout_row_ =
        make_value_setting({.label = "Connect timeout (s)",
                            .title = "DOWNLOAD CONNECT TIMEOUT",
                            .value = &download_timeout_text_,
                            .choices = {{"15", "Fast networks"},
                                        {"30", "Default"},
                                        {"60", "Slow servers"},
                                        {"120", "Very slow servers"}},
                            .validate = number_validator(1, 600, "The timeout")});
}

/// @brief Names the selected optimization preset.
///
/// @return `none`, `safe`, `aggressive`, `native`, or `custom`; empty when the selection is
///         out of range.
/// @throws None.
std::string_view ConfigMenu::Session::selected_optimization_preset() const
{
    if (selected_optimization_preset_ < 0 ||
        std::cmp_greater_equal(selected_optimization_preset_, optimization_preset_values_.size()))
    {
        return {};
    }
    return optimization_preset_values_[static_cast<std::size_t>(selected_optimization_preset_)];
}

/// @brief Tells whether the selected optimization preset is `custom`.
///
/// @return True when the flag rows are edited by hand.
/// @throws None.
bool ConfigMenu::Session::custom_optimization_selected() const
{
    return selected_optimization_preset() == "custom";
}

/// @brief Creates the Target CPU, Target architecture, and CPU preset files rows.
///
/// @details The CPU list and the architectures follow the presets loaded from the
/// shipped directory and the edited preset paths; a CPU narrows the architectures to
/// those it runs.
///
/// @throws None.
void ConfigMenu::Session::build_target_cpu_controls()
{
    target_cpu_row_ = make_value_setting(
        {.label = "Target CPU",
         .title = "SELECT TARGET CPU",
         .value = &target_cpu_,
         .empty_text = "generic",
         .empty_description = "The generic processor of the target architecture",
         .choices_source = [this] { return cpu_preset_choices(cpu_presets_.catalog); },
         .allow_custom = false,
         .hint = "CPU preset (docs/cpu-presets.md).",
         .on_change = [this] { apply_target_cpu(); },
         .status = [this]
         { return target_cpu_status(cpu_presets_.catalog, target_cpu_, target_arch_); }});
    architecture_row_ = make_value_setting(
        {.label = "Target architecture",
         .title = "SELECT TARGET ARCHITECTURE",
         .value = &target_arch_,
         .choices_source = [this]
         { return target_arch_choices(cpu_presets_.catalog.find(target_cpu_)); },
         .hint = "Machine name used in the target triplet.",
         .validate = [this](std::string_view arch) -> std::string
         {
             const core::CpuPreset *cpu = cpu_presets_.catalog.find(target_cpu_);
             if (cpu == nullptr || cpu->supports_arch(arch))
                 return {};
             return "Target CPU " + cpu->id + " does not run " + std::string(arch) + ".";
         }});
    cpu_preset_paths_row_ = make_value_setting(
        {.label = "CPU preset files",
         .title = "CPU PRESET FILES AND DIRECTORIES",
         .value = &cpu_preset_paths_text_,
         .empty_text = "shipped presets only",
         .hint = "Comma-separated .toml files or directories of [[cpu]] entries.",
         .on_change = [this] { reload_cpu_presets(); },
         .status =
             [this]
         {
             return cpu_presets_.error.empty()
                        ? std::to_string(cpu_presets_.catalog.presets().size()) + " presets"
                        : std::string("⚠ not read");
         }});
}

/// @brief Follows a new target CPU: an architecture it does not run becomes its preferred
///        one, and the built-in optimization flags are filled in again.
///
/// @throws std::runtime_error If the selected optimization preset is not supported (never for
///         the presets the menu lists).
void ConfigMenu::Session::apply_target_cpu()
{
    const core::CpuPreset *cpu = cpu_presets_.catalog.find(target_cpu_);
    if (cpu != nullptr && !cpu->supports_arch(target_arch_))
        target_arch_ = cpu->archs.front();
    apply_optimization_preset();
}

/// @brief Reads the CPU presets again after the preset paths changed.
///
/// @details A path that cannot be read leaves only the shipped presets; the page shows
/// why, and saving is refused until it is fixed.
///
/// @throws std::runtime_error If the selected optimization preset is not supported (never for
///         the presets the menu lists).
void ConfigMenu::Session::reload_cpu_presets()
{
    cpu_presets_ = load_menu_cpu_presets(detail::split_comma_list(cpu_preset_paths_text_));
    apply_target_cpu();
}

/// @brief Creates the optimization preset selector and the custom flag rows.
///
/// @throws None.
void ConfigMenu::Session::build_optimization_controls()
{
    /// @brief Reapplies built-in compiler flags after modal selection.
    make_choice_selector(
        "SELECT OPTIMIZATION PRESET", "Optimization preset", optimization_preset_values_,
        optimization_preset_labels_, optimization_preset_descriptions_,
        selected_optimization_preset_, optimization_selector_text_,
        [this](int) { apply_optimization_preset(); }, optimization_preset_selector_);
    const auto flag_row =
        [this](const std::string &label, std::string *value, const std::string &example)
    {
        return make_value_setting({.label = label,
                                   .title = label,
                                   .value = value,
                                   .empty_text = "none",
                                   .hint = "For example: " + example});
    };
    optimization_cflags_row_ = flag_row("CFLAGS", &optimization_cflags_, "-O3 -pipe -march=native");
    optimization_cxxflags_row_ =
        flag_row("CXXFLAGS", &optimization_cxxflags_, "-O3 -pipe -march=native");
    optimization_ldflags_row_ = flag_row("LDFLAGS", &optimization_ldflags_, "-Wl,-O1,--as-needed");
    optimization_rustflags_row_ =
        flag_row("RUSTFLAGS", &optimization_rustflags_, "-C target-cpu=native -C opt-level=3");
}

/// @brief Populates the optimization flags when a built-in preset or the target CPU changes.
///
/// @details The flags include the edited target CPU's, as `build` will compute them; a
/// target CPU missing from the catalog or combined with `native` is left out here and
/// refused on save.
///
/// @throws std::runtime_error If the preset is not supported.
void ConfigMenu::Session::apply_optimization_preset()
{
    const std::string_view preset = selected_optimization_preset();
    if (preset.empty() || preset == "custom")
        return;
    core::DistroConfig preset_config = config_;
    preset_config.optimize_preset = preset;
    preset_config.target_cpu = target_cpu_;
    const core::OptimizationFlags flags =
        menu_optimization_flags(preset_config, cpu_presets_.catalog);
    optimization_cflags_ = flags.cflags;
    optimization_cxxflags_ = flags.cxxflags;
    optimization_ldflags_ = flags.ldflags;
    optimization_rustflags_ = flags.rustflags;
}

/// @brief Creates the Disk Image rows, selectors, and initramfs checkbox.
///
/// @throws None.
void ConfigMenu::Session::build_image_controls()
{
    image_output_row_ = make_value_setting({.label = "Output path",
                                            .title = "DISK IMAGE OUTPUT",
                                            .value = &image_output_,
                                            .hint = "Host path of the disk image."});
    image_size_row_ = make_value_setting({.label = "Disk size",
                                          .title = "SELECT DISK SIZE",
                                          .value = &image_size_,
                                          .choices = {{"auto", "Fit the system with headroom"},
                                                      {"8G", "8 GiB"},
                                                      {"16G", "16 GiB"},
                                                      {"32G", "32 GiB"}},
                                          .hint = "auto, or a size such as 20G or 8192M.",
                                          .validate = characters_validator("", "The size")});
    image_esp_size_row_ = make_value_setting(
        {.label = "ESP size (MiB)",
         .title = "EFI SYSTEM PARTITION SIZE",
         .value = &image_esp_size_text_,
         .choices = {{"256", "Default"}, {"512", "Room for several kernels"}, {"1024", "Large"}},
         .validate = number_validator(33, 65536, "The ESP size")});
    image_cmdline_row_ = make_value_setting({.label = "Kernel cmdline",
                                             .title = "KERNEL COMMAND LINE",
                                             .value = &image_kernel_cmdline_,
                                             .empty_text = "none",
                                             .empty_description = "Only the root= argument",
                                             .choices = {{"rw quiet", "Default"},
                                                         {"rw", "Show boot messages"},
                                                         {"rw quiet loglevel=3", "Errors only"}},
                                             .hint = "Kernel arguments added after root=."});
    make_choice_selector("SELECT IMAGE FORMAT", "Image format", image_formats_, image_formats_,
                         image_format_descriptions_, image_format_index_,
                         image_format_selector_text_, {}, image_format_selector_);
    make_choice_selector("SELECT BOOT MODE", "Boot mode", image_boot_modes_, image_boot_modes_,
                         image_boot_descriptions_, image_boot_mode_index_,
                         image_boot_selector_text_, {}, image_boot_selector_);
    image_initramfs_checkbox_ =
        Checkbox("Generate initramfs if missing", &image_generate_initramfs_, mc_checkbox_option());
}

/// @brief Creates the empty container of the Book Placeholders rows.
///
/// @details The rows depend on the package selection, so
/// refresh_placeholder_settings() fills the container when the page opens.
///
/// @throws None.
void ConfigMenu::Session::build_placeholder_controls()
{
    placeholder_rows_container_ = Container::Vertical({});
}

/// @brief Returns the configuration with the `[system]` values edited in this session.
///
/// @return Copy of the configuration whose hostname, domain, keymap, and first user give
///         the defaults.
/// @throws None.
core::DistroConfig ConfigMenu::Session::edited_system_config() const
{
    core::DistroConfig config = config_;
    config.hostname = hostname_;
    config.domain_name = domain_name_;
    config.keymap = keymap_;
    config.accounts.users.clear();
    for (const UserEdit &edit : user_edit_values())
    {
        config.accounts.users.push_back(user_account_from(edit));
    }
    return config;
}

/// @brief Lists the placeholders of the selected and pulled-in packages and rebuilds their rows.
///
/// @details A row the user has not edited shows the configured value, else
/// the default from the current `[system]` values; an edited row keeps its value.
///
/// @throws None.
void ConfigMenu::Session::refresh_placeholder_settings()
{
    placeholder_settings_ = list_placeholder_settings(
        available_packages_,
        [this](const core::PackageNode &package)
        {
            return browser_.package_selection(package) != SelectionState::None ||
                   browser_.is_implied(package.node_id);
        },
        placeholder_rules_, edited_system_config());
    placeholder_rows_.clear();
    placeholder_rows_container_->DetachAllChildren();
    for (const PlaceholderSetting &setting : placeholder_settings_)
    {
        const std::string key = setting.key;
        placeholder_books_.insert_or_assign(key, setting.book);
        if (!placeholder_edited_.contains(key))
        {
            placeholder_values_[key] = setting.effective_value();
        }
        // A password always has a value: an empty one falls back to the default.
        const bool password = core::is_password_placeholder(key);
        std::vector<ValueChoice> choices;
        if (setting.default_value)
        {
            choices.push_back(
                {*setting.default_value, password ? "Default password" : "Default from [system]"});
        }
        const std::string description =
            setting.description.empty() ? "Value the book asks for." : setting.description + ".";
        const Component row = make_value_setting(
            {.label = key,
             .title = "BOOK PLACEHOLDER " + key,
             .value = &placeholder_values_[key],
             .empty_text = password ? std::string(core::kDefaultPlaceholderPassword) + " (default)"
                                    : std::string("commands left out"),
             .empty_description = password
                                      ? std::string("Use the default password")
                                      : std::string("Leave the book commands that need it out of "
                                                    "the build"),
             .choices = std::move(choices),
             .hint = description + " Stored in [replaceables] of distro.toml.",
             .on_change = [this, key] { placeholder_edited_.insert(key); }});
        placeholder_rows_.push_back(row);
        placeholder_rows_container_->Add(row);
    }
}
} // namespace alfs::tui
