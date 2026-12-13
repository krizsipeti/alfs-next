#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Creates the System & Locale and Kernel & Storage text inputs.
///
/// @throws None.
void ConfigMenu::Session::build_system_controls()
{
    hostname_input_ = Input(&hostname_, "hostname", mc_input_option());
    timezone_input_ = Input(&timezone_, "Region/City", mc_input_option());
    locale_input_ = Input(&locale_, "C.UTF-8", mc_input_option());
    keymap_input_ = Input(&keymap_, "us", mc_input_option());
    console_font_input_ = Input(&console_font_, "Lat2-Terminus16", mc_input_option());
    console_loglevel_input_ = Input(&console_loglevel_text_, "0 = default", mc_input_option());
    make_choice_selector("SELECT LOCALE SET", "Glibc locales", locale_set_values_,
                         locale_set_labels_, locale_set_descriptions_, selected_locale_set_,
                         locale_set_selector_text_, {}, locale_set_selector_);
    paper_size_input_ = Input(&paper_size_, "A4 or letter", mc_input_option());
    network_device_input_ = Input(&network_device_, "enp0s3 or eth0", mc_input_option());
    ip_address_input_ = Input(&ip_address_, "192.168.1.10/24", mc_input_option());
    gateway_input_ = Input(&gateway_, "192.168.1.1", mc_input_option());
    dns_server_input_ = Input(&dns_server_, "1.1.1.1", mc_input_option());
    secondary_dns_server_input_ = Input(&secondary_dns_server_, "9.9.9.9", mc_input_option());
    domain_name_input_ = Input(&domain_name_, "localdomain", mc_input_option());
    kernel_config_input_ = Input(&kernel_config_, "/path/to/.config", mc_input_option());
    root_device_input_ = Input(&root_device_, "/dev/sda2", mc_input_option());
    root_fstype_input_ = Input(&root_fstype_, "ext4", mc_input_option());
    fstab_file_input_ = Input(&fstab_file_, "/path/to/fstab (optional)", mc_input_option());
}

/// @brief Creates the dependency toggles and the build, tracking, and packaging controls.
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
    /// @brief Stores the canonical test-level value selected by the user.
    make_choice_selector(
        "SELECT PACKAGE TEST LEVEL", "Package test level", test_level_values_, test_level_labels_,
        test_level_descriptions_, selected_test_level_, test_level_selector_text_,
        [this](int selected)
        { config_.test_level = test_level_values_[static_cast<std::size_t>(selected)]; },
        test_level_selector_);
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
    track_method_visible_ = Maybe(track_method_selector_, [this] { return config_.track_files; });
    package_dir_input_ = Input(&config_.package_dir, "./packages", mc_input_option());
    temp_system_output_input_ =
        Input(&config_.temp_system_output, "./alfs-temp-system.tar.zst", mc_input_option());
    keep_build_trees_input_ = Input(&keep_build_trees_text_, "linux", mc_input_option());
    download_retries_input_ = Input(&download_retries_text_, "4", mc_input_option());
    download_timeout_input_ = Input(&download_timeout_text_, "30", mc_input_option());
}

/// @brief Creates the optimization preset selector and the custom flag inputs.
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
    InputOption optimization_input_option = mc_input_option();
    /// @brief Switches the preset selection to custom when a flag is edited.
    optimization_input_option.on_change = [this]
    {
        if (!updating_optimization_preset_)
        {
            selected_optimization_preset_ = 3;
            optimization_selector_text_ =
                format_selector_row("Optimization preset", optimization_preset_labels_[3]);
        }
    };
    optimization_cflags_input_ =
        Input(&optimization_cflags_, "-O3 -pipe -march=native", optimization_input_option);
    optimization_cxxflags_input_ =
        Input(&optimization_cxxflags_, "-O3 -pipe -march=native", optimization_input_option);
    optimization_ldflags_input_ =
        Input(&optimization_ldflags_, "-Wl,-O1,--as-needed", optimization_input_option);
    optimization_rustflags_input_ = Input(
        &optimization_rustflags_, "-C target-cpu=native -C opt-level=3", optimization_input_option);
}

/// @brief Populates optimization inputs when a built-in preset is selected.
///
/// @throws std::runtime_error If the preset is not supported.
void ConfigMenu::Session::apply_optimization_preset()
{
    if (selected_optimization_preset_ < 0 ||
        selected_optimization_preset_ >= static_cast<int>(optimization_preset_values_.size()) ||
        optimization_preset_values_[static_cast<std::size_t>(selected_optimization_preset_)] ==
            "custom")
    {
        return;
    }
    updating_optimization_preset_ = true;
    core::DistroConfig preset_config = config_;
    preset_config.optimize_preset =
        optimization_preset_values_[static_cast<std::size_t>(selected_optimization_preset_)];
    const core::OptimizationFlags flags = preset_config.effective_optimization_flags();
    optimization_cflags_ = flags.cflags;
    optimization_cxxflags_ = flags.cxxflags;
    optimization_ldflags_ = flags.ldflags;
    optimization_rustflags_ = flags.rustflags;
    updating_optimization_preset_ = false;
}

/// @brief Creates the Disk Image inputs, selectors, and initramfs checkbox.
///
/// @throws None.
void ConfigMenu::Session::build_image_controls()
{
    image_output_input_ = Input(&image_output_, "./alfs-disk.img", mc_input_option());
    image_size_input_ = Input(&image_size_, "auto, 4G, 8192M", mc_input_option());
    image_esp_size_input_ = Input(&image_esp_size_text_, "256", mc_input_option());
    image_cmdline_input_ = Input(&image_kernel_cmdline_, "rw quiet", mc_input_option());
    make_choice_selector("SELECT IMAGE FORMAT", "Image format", image_formats_, image_formats_,
                         image_format_descriptions_, image_format_index_,
                         image_format_selector_text_, {}, image_format_selector_);
    make_choice_selector("SELECT BOOT MODE", "Boot mode", image_boot_modes_, image_boot_modes_,
                         image_boot_descriptions_, image_boot_mode_index_,
                         image_boot_selector_text_, {}, image_boot_selector_);
    image_initramfs_checkbox_ =
        Checkbox("Generate initramfs if missing", &image_generate_initramfs_, mc_checkbox_option());
}

/// @brief Creates the categorized Settings Main Menu with its breadcrumb.
///
/// @return Scrollable settings category list.
/// @throws None.
Component ConfigMenu::Session::make_settings_main_page()
{
    auto settings_main_page_content = Container::Vertical({settings_main_menu_});
    return Renderer(
        settings_main_page_content,
        [this]
        {
            Elements categories = {text("  *** Book & Target ***") | color(Color::Yellow) | bold,
                                   settings_category_buttons_[0]->Render(),
                                   settings_category_buttons_[1]->Render(),
                                   text("  *** Build & Layout ***") | color(Color::Yellow) | bold,
                                   settings_category_buttons_[2]->Render(),
                                   settings_category_buttons_[3]->Render(),
                                   settings_category_buttons_[4]->Render(),
                                   text("  *** System & Image ***") | color(Color::Yellow) | bold,
                                   settings_category_buttons_[5]->Render(),
                                   settings_category_buttons_[6]->Render(),
                                   settings_category_buttons_[7]->Render()};
            Element body =
                vbox(std::move(categories)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue),
                         text("Settings Main Menu") | color(Color::Cyan) | bold, body,
                         text("Enter: open category  |  Esc: return to package browser") | dim}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the profile, target, identity, and custom recipe settings page.
///
/// @return Scrollable Book & Distribution settings page.
/// @throws None.
Component ConfigMenu::Session::make_distribution_page()
{
    auto distribution_page_content = Container::Vertical(
        {settings_back_menus_[0], base_system_selector_, book_focus_selector_,
         init_system_selector_, name_input_, architecture_input_, custom_file_input_});
    return Renderer(
        distribution_page_content,
        [this]
        {
            Elements rows = {settings_back_menus_[0]->Render(),
                             text("  *** Profile & Base ***") | color(Color::Yellow) | bold,
                             base_system_selector_->Render()};
            if (selected_book_focus_ == 2)
            {
                rows.push_back(text("  GLFS requires MLFS; the base system is locked to MLFS.") |
                               color(Color::Yellow) | dim);
            }
            rows.push_back(book_focus_selector_->Render());
            rows.push_back(init_system_selector_->Render());
            rows.push_back(text("  *** Identity & Custom Recipes ***") | color(Color::Yellow) |
                           bold);
            rows.push_back(render_input_row("Distribution name:", name_input_));
            rows.push_back(render_input_row("Target architecture:", architecture_input_));
            rows.push_back(render_input_row("Custom packages TOML:", custom_file_input_));
            Element body =
                vbox(std::move(rows)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Book & Distribution") | color(Color::Yellow) |
                             bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the dependency traversal and virtual-provider settings page.
///
/// @return Scrollable Dependencies settings page.
/// @throws None.
Component ConfigMenu::Session::make_dependencies_page()
{
    auto dependencies_page_content =
        Container::Vertical({settings_back_menus_[1], toggle_rec_, toggle_opt_, mta_selector_});
    return Renderer(
        dependencies_page_content,
        [this]
        {
            Element body =
                vbox({settings_back_menus_[1]->Render(),
                      text("  *** Dependency Traversal ***") | color(Color::Yellow) | bold,
                      toggle_rec_->Render(), toggle_opt_->Render(),
                      text("  *** Virtual Providers ***") | color(Color::Yellow) | bold,
                      mta_selector_->Render()}) |
                vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Dependencies") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the package build, test, tracking, and packaging settings page.
///
/// @return Scrollable Build Settings page.
/// @throws None.
Component ConfigMenu::Session::make_build_settings_page()
{
    auto build_settings_page_content = Container::Vertical(
        {settings_back_menus_[2], jobs_input_, test_level_selector_, keep_build_trees_input_,
         toggle_track_files_, track_method_visible_, toggle_del_la_files_, toggle_strip_binaries_,
         package_format_selector_});
    return Renderer(
        build_settings_page_content,
        [this]
        {
            Elements rows = {settings_back_menus_[2]->Render(),
                             text("  *** Compilation & Testing ***") | color(Color::Yellow) | bold,
                             render_input_row("Parallel jobs:", jobs_input_),
                             test_level_selector_->Render(),
                             render_input_row("Keep build trees:", keep_build_trees_input_),
                             text("  *** Post-Build & Packaging ***") | color(Color::Yellow) | bold,
                             toggle_track_files_->Render()};
            if (config_.track_files)
            {
                rows.push_back(track_method_selector_->Render());
            }
            rows.push_back(toggle_del_la_files_->Render());
            rows.push_back(toggle_strip_binaries_->Render());
            rows.push_back(package_format_selector_->Render());
            Element body =
                vbox(std::move(rows)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Build Settings") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the source cache, package output, and Chapter 7 snapshot settings page.
///
/// @return Scrollable Build Layout & Sources page.
/// @throws None.
Component ConfigMenu::Session::make_build_layout_page()
{
    auto package_dir_visible =
        Maybe(package_dir_input_, [this] { return selected_package_format_ != 0; });
    auto temp_system_output_visible =
        Maybe(temp_system_output_input_, [this] { return config_.save_temp_system; });
    auto build_layout_page_content = Container::Vertical(
        {settings_back_menus_[3], cache_dir_input_, source_cache_dir_input_,
         download_retries_input_, download_timeout_input_, toggle_save_temp_system_,
         temp_system_output_visible, package_dir_visible});
    return Renderer(
        build_layout_page_content,
        [this]
        {
            Elements rows = {settings_back_menus_[3]->Render(),
                             text("  *** Source Caches ***") | color(Color::Yellow) | bold,
                             render_input_row("Source cache directory:", cache_dir_input_),
                             render_input_row("Prefetched source dir:", source_cache_dir_input_),
                             render_input_row("Download retries:", download_retries_input_),
                             render_input_row("Download timeout (s):", download_timeout_input_),
                             text("  *** Outputs & Snapshots ***") | color(Color::Yellow) | bold,
                             toggle_save_temp_system_->Render()};
            if (config_.save_temp_system)
            {
                rows.push_back(
                    render_input_row("Temp system snapshot path:", temp_system_output_input_));
            }
            if (selected_package_format_ != 0)
            {
                rows.push_back(render_input_row("Package output directory:", package_dir_input_));
            }
            Element body =
                vbox(std::move(rows)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Build Layout & Sources") |
                             color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the optimization preset page with its optional custom compiler flags.
///
/// @return Scrollable Optimization settings page.
/// @throws None.
Component ConfigMenu::Session::make_optimization_page()
{
    const auto custom_preset = [this]
    {
        return selected_optimization_preset_ == 3;
    };
    auto optimization_page_content =
        Container::Vertical({settings_back_menus_[4], optimization_preset_selector_,
                             Maybe(optimization_cflags_input_, custom_preset),
                             Maybe(optimization_cxxflags_input_, custom_preset),
                             Maybe(optimization_ldflags_input_, custom_preset),
                             Maybe(optimization_rustflags_input_, custom_preset)});
    return Renderer(
        optimization_page_content,
        [this]
        {
            Elements rows = {settings_back_menus_[4]->Render(),
                             text("  *** Compiler & Linker Optimization ***") |
                                 color(Color::Yellow) | bold,
                             optimization_preset_selector_->Render()};
            if (selected_optimization_preset_ == 3)
            {
                rows.push_back(render_input_row("CFLAGS:", optimization_cflags_input_));
                rows.push_back(render_input_row("CXXFLAGS:", optimization_cxxflags_input_));
                rows.push_back(render_input_row("LDFLAGS:", optimization_ldflags_input_));
                rows.push_back(render_input_row("RUSTFLAGS:", optimization_rustflags_input_));
            }
            rows.push_back(
                text("  Flags apply only to eligible chroot packages not in opt_blacklist.toml.") |
                dim);
            Element body =
                vbox(std::move(rows)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Optimization") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the locale and optional network override settings page.
///
/// @return Scrollable System & Locale settings page.
/// @throws None.
Component ConfigMenu::Session::make_system_page()
{
    auto system_page_content = Container::Vertical(
        {settings_back_menus_[5], hostname_input_, timezone_input_, locale_input_,
         locale_set_selector_, keymap_input_, console_font_input_, console_loglevel_input_,
         paper_size_input_, network_device_input_, ip_address_input_, gateway_input_,
         dns_server_input_, secondary_dns_server_input_, domain_name_input_});
    return Renderer(
        system_page_content,
        [this]
        {
            Element body =
                vbox({settings_back_menus_[5]->Render(),
                      text("  *** Host & Locale ***") | color(Color::Yellow) | bold,
                      render_input_row("Hostname:", hostname_input_),
                      render_input_row("Timezone:", timezone_input_),
                      render_input_row("Locale:", locale_input_), locale_set_selector_->Render(),
                      render_input_row("Console keymap:", keymap_input_),
                      render_input_row("Console font:", console_font_input_),
                      render_input_row("Console log level:", console_loglevel_input_),
                      render_input_row("Paper size:", paper_size_input_),
                      text("  *** Network Overrides (systemd) ***") | color(Color::Yellow) | bold,
                      render_input_row("Network device:", network_device_input_),
                      render_input_row("IP address:", ip_address_input_),
                      render_input_row("Gateway:", gateway_input_),
                      render_input_row("DNS server:", dns_server_input_),
                      render_input_row("Secondary DNS:", secondary_dns_server_input_),
                      render_input_row("Domain name:", domain_name_input_)}) |
                vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> System & Locale (Ch. 8-9)") |
                             color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the kernel configuration and root filesystem settings page.
///
/// @return Scrollable Kernel & Storage settings page.
/// @throws None.
Component ConfigMenu::Session::make_kernel_page()
{
    auto kernel_page_content =
        Container::Vertical({settings_back_menus_[6], kernel_config_input_, root_device_input_,
                             root_fstype_input_, fstab_file_input_});
    return Renderer(
        kernel_page_content,
        [this]
        {
            std::string kernel_status;
            bool kernel_config_valid = false;
            if (kernel_config_.empty())
            {
                kernel_status = "No kernel .config specified; make defconfig will be used.";
            }
            else
            {
                std::error_code ec;
                kernel_config_valid = std::filesystem::is_regular_file(kernel_config_, ec) && !ec;
                kernel_status =
                    kernel_config_valid
                        ? "Kernel config file exists."
                        : "Warning: kernel config file does not exist or is not a regular file.";
            }
            Element body =
                vbox({settings_back_menus_[6]->Render(),
                      text("  *** Kernel Configuration ***") | color(Color::Yellow) | bold,
                      render_input_row("Kernel .config path:", kernel_config_input_),
                      text("  " + kernel_status) |
                          (kernel_config_.empty() || kernel_config_valid ? color(Color::Green)
                                                                         : color(Color::Red)),
                      text("  *** Root Filesystem ***") | color(Color::Yellow) | bold,
                      render_input_row("Root device:", root_device_input_),
                      render_input_row("Root filesystem type:", root_fstype_input_),
                      render_input_row("Custom fstab file:", fstab_file_input_),
                      text(fstab_file_.empty()
                               ? "  /etc/fstab is generated from the root device and type."
                               : "  This file replaces the generated /etc/fstab.") |
                          dim}) |
                vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Kernel & Storage (Ch. 10)") |
                             color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the output, boot, partition, and initramfs image settings page.
///
/// @return Scrollable Disk Image settings page.
/// @throws None.
Component ConfigMenu::Session::make_image_page()
{
    auto image_page_content =
        Container::Vertical({settings_back_menus_[7], image_output_input_, image_format_selector_,
                             image_size_input_, image_boot_selector_, image_esp_size_input_,
                             image_initramfs_checkbox_, image_cmdline_input_});
    return Renderer(
        image_page_content,
        [this]
        {
            Element body = vbox({settings_back_menus_[7]->Render(),
                                 text("  *** Output & Format ***") | color(Color::Yellow) | bold,
                                 render_input_row("Output path:", image_output_input_),
                                 image_format_selector_->Render(),
                                 render_input_row("Disk size:", image_size_input_),
                                 text("  *** Boot & Partitions ***") | color(Color::Yellow) | bold,
                                 image_boot_selector_->Render(),
                                 render_input_row("ESP size (MiB):", image_esp_size_input_),
                                 image_initramfs_checkbox_->Render(),
                                 render_input_row("Kernel cmdline:", image_cmdline_input_)}) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> Disk Image") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}
} // namespace alfs::tui
