#include "alfs/core/ArchRules.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Renders a yellow section heading of a settings page.
/// @param title Heading text.
/// @return Heading row.
/// @throws None.
Element heading(std::string_view title)
{
    return text("  *** " + std::string(title) + " ***") | color(Color::Yellow) | bold;
}

/// @brief Columns of a settings page row that are not the note's text: the window and page
/// borders, the scroll indicator, and the note's indent.
constexpr int kNoteChromeWidth = 7;

/// @brief Renders a dim explanation line of a settings page, wrapped at the page's width.
///
/// @details The page's frame scrolls in both directions, so a paragraph in it would be laid out
/// on one row as wide as its text and cut off at the page's edge; limiting its width to what the
/// terminal leaves for the page makes a long note wrap, indented under its first row.
/// @param line Text.
/// @return Note row.
/// @throws None.
Element note(std::string_view line)
{
    const int width = std::max(20, Terminal::Size().dimx - kNoteChromeWidth);
    return hbox({text("  "), paragraph(std::string(line)) | size(WIDTH, LESS_THAN, width)}) | dim;
}

/// @brief Terminal height from which a page made with `fill_height` lays out its rows in the
/// screen's height; below it such a page scrolls as a whole, like every other settings page, so
/// its list does not shrink away.
constexpr int kMinFillHeight = 30;

/// @brief Tells whether a page made with `fill_height` fills the screen now.
/// @return True when the terminal is at least kMinFillHeight rows high.
/// @throws None.
bool fills_screen()
{
    return Terminal::Size().dimy >= kMinFillHeight;
}
} // namespace

/// @brief Creates a settings page: its Back entry, its rows, and its breadcrumb frame.
///
/// @param page One-based page number (index into the Back menus plus one).
/// @param title Page title shown in the breadcrumb.
/// @param rows Focusable rows in navigation order, after the Back entry.
/// @param render_rows Renders the rows, headings, and notes.
/// @param fill_height When true, and the terminal is at least kMinFillHeight rows high, the rows
/// are laid out in the page's height instead of scrolling as a whole: a row that may shrink (such
/// as a framed list with `yflex_shrink`) takes what the other rows leave, so a long list fills a
/// tall terminal and scrolls on its own.
/// @return Scrollable page.
/// @throws None.
Component ConfigMenu::Session::make_settings_page(int page, std::string title, Components rows,
                                                  std::function<Elements()> render_rows,
                                                  bool fill_height)
{
    const Component back = settings_back_menus_[static_cast<std::size_t>(page - 1)];
    rows.insert(rows.begin(), back);
    return Renderer(
        Container::Vertical(std::move(rows)),
        [back, title = std::move(title), render_rows = std::move(render_rows), fill_height]
        {
            Elements lines = {back->Render()};
            for (Element &line : render_rows())
            {
                lines.push_back(std::move(line));
            }
            const bool fill = fill_height && fills_screen();
            if (fill)
            {
                lines.push_back(filler());
            }
            const Element body = fill ? vbox(std::move(lines)) | flex | kMcPanelBackground
                                      : vbox(std::move(lines)) | vscroll_indicator | frame | flex |
                                            kMcPanelBackground;
            return vbox({text("(Top) -> Settings -> " + title) | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue), body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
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
            const auto button = [this](std::size_t index)
            {
                return settings_category_buttons_[index]->Render();
            };
            Elements categories = {heading("Target System"),
                                   button(0),
                                   button(1),
                                   button(2),
                                   button(3),
                                   button(4),
                                   button(5),
                                   button(6),
                                   heading("Build Process"),
                                   button(7),
                                   button(8),
                                   button(9),
                                   heading("Disk Image"),
                                   button(10),
                                   heading("Book Commands"),
                                   button(11),
                                   heading("Accounts"),
                                   button(12)};
            const Element body =
                vbox(std::move(categories)) | vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({text("(Top) -> Settings") | color(Color::Yellow) | bold,
                         separator() | color(kMcBorder) | bgcolor(kMcBlue),
                         text("Settings Main Menu") | color(Color::Cyan) | bold, body,
                         text("Enter: open category  |  Esc: return to package browser") | dim}) |
                   flex | kMcPanelBackground | kMcFrame;
        });
}

/// @brief Creates the profile, book, init system, architecture, and custom recipe page.
///
/// @return Profile & Books page.
/// @throws None.
Component ConfigMenu::Session::make_profile_page()
{
    return make_settings_page(
        1, "Profile & Books",
        {base_system_selector_, book_focus_selector_, init_system_selector_, target_cpu_row_,
         architecture_row_, cpu_preset_paths_row_, custom_file_row_, blfs_overlay_row_,
         book_revision_rows_[0], book_revision_rows_[1], book_revision_rows_[2],
         book_revision_rows_[3], book_revision_rows_[4]},
        [this]
        {
            Elements rows = {heading("Books & Base System"), base_system_selector_->Render()};
            if (selected_book_focus_ == 2)
            {
                rows.push_back(note("GLFS requires MLFS; the base system is locked to MLFS.") |
                               color(Color::Yellow));
            }
            rows.push_back(book_focus_selector_->Render());
            rows.push_back(init_system_selector_->Render());
            rows.push_back(heading("Target & Custom Recipes"));
            rows.push_back(target_cpu_row_->Render());
            rows.push_back(architecture_row_->Render());
            // Shown as soon as the CPU, the architecture, or the base system makes the pair
            // invalid, not only when saving refuses it.
            if (const std::string problem =
                    core::target_arch_problem(edited_profile(), target_arch_);
                !problem.empty())
                rows.push_back(note("⚠ " + problem) | color(Color::Yellow));
            rows.push_back(cpu_preset_paths_row_->Render());
            if (!cpu_presets_.error.empty())
                rows.push_back(note("CPU preset files not read: " + cpu_presets_.error) |
                               color(Color::Yellow));
            rows.push_back(custom_file_row_->Render());
            rows.push_back(blfs_overlay_row_->Render());
            if (!blfs_overlay_text_.empty())
                rows.push_back(note("Overlay pages are read when the books are loaded again "
                                    "(save, then reopen the menu)."));
            rows.push_back(heading("Book Revisions"));
            for (const Component &row : book_revision_rows_)
            {
                rows.push_back(row->Render());
            }
            return rows;
        });
}

/// @brief Creates the dependency traversal and virtual-provider page.
///
/// @return Dependencies page.
/// @throws None.
Component ConfigMenu::Session::make_dependencies_page()
{
    return make_settings_page(2, "Dependencies", {toggle_rec_, toggle_opt_, mta_selector_},
                              [this]
                              {
                                  return Elements{heading("Dependency Traversal"),
                                                  toggle_rec_->Render(), toggle_opt_->Render(),
                                                  heading("Virtual Providers"),
                                                  mta_selector_->Render()};
                              });
}

/// @brief Creates the distribution name, hostname, time zone, and locale page.
///
/// @return System Identity & Locale page.
/// @throws None.
Component ConfigMenu::Session::make_identity_page()
{
    return make_settings_page(3, "System Identity & Locale",
                              {name_row_, hostname_row_, timezone_row_, locale_row_,
                               locale_set_selector_, paper_size_row_},
                              [this]
                              {
                                  return Elements{
                                      heading("Identity"),
                                      name_row_->Render(),
                                      hostname_row_->Render(),
                                      heading("Time & Locale"),
                                      timezone_row_->Render(),
                                      locale_row_->Render(),
                                      locale_set_selector_->Render(),
                                      paper_size_row_->Render(),
                                      note("Glibc locales and paper size change package commands: "
                                           "generate the plan again after changing them.")};
                              });
}

/// @brief Creates the console keymap, font, and log level page.
///
/// @return Console page.
/// @throws None.
Component ConfigMenu::Session::make_console_page()
{
    return make_settings_page(4, "Console", {keymap_row_, console_font_row_, console_loglevel_row_},
                              [this]
                              {
                                  return Elements{heading("Virtual Console"), keymap_row_->Render(),
                                                  console_font_row_->Render(),
                                                  console_loglevel_row_->Render()};
                              });
}

/// @brief Creates the network mode page with the rows the chosen mode uses.
///
/// @return Network page.
/// @throws None.
Component ConfigMenu::Session::make_network_page()
{
    const auto configured = [this]
    {
        return selected_network_mode_ != 0;
    };
    const auto is_static = [this]
    {
        return selected_network_mode_ == 2;
    };
    return make_settings_page(
        5, "Network",
        {network_mode_selector_, Maybe(network_device_row_, configured),
         Maybe(ip_address_row_, is_static), Maybe(gateway_row_, is_static),
         Maybe(dns_server_row_, is_static), Maybe(secondary_dns_server_row_, is_static),
         Maybe(domain_name_row_, is_static)},
        [this]
        {
            Elements rows = {heading("Network Configuration"), network_mode_selector_->Render()};
            if (selected_network_mode_ == 0)
            {
                rows.push_back(note("No network configuration files are written."));
                return rows;
            }
            rows.push_back(network_device_row_->Render());
            if (selected_network_mode_ == 1)
            {
                rows.push_back(note("The address, gateway, DNS servers, and domain come from the "
                                    "DHCP server."));
                if (selected_init_system_ == 1)
                {
                    rows.push_back(note("SysV DHCP uses the BLFS dhcpcd package; select "
                                        "blfs:dhcpcd.") |
                                   color(Color::Yellow));
                }
                return rows;
            }
            rows.push_back(heading("Static Address"));
            rows.push_back(ip_address_row_->Render());
            rows.push_back(gateway_row_->Render());
            rows.push_back(heading("Name Resolution"));
            rows.push_back(dns_server_row_->Render());
            rows.push_back(secondary_dns_server_row_->Render());
            rows.push_back(domain_name_row_->Render());
            return rows;
        });
}

/// @brief Creates the kernel configuration and root filesystem page.
///
/// @return Kernel & Storage page.
/// @throws None.
Component ConfigMenu::Session::make_kernel_page()
{
    return make_settings_page(
        6, "Kernel & Storage",
        {kernel_version_row_, kernel_headers_row_, kernel_config_row_,
         kernel_package_options_checkbox_, firmware_revision_row_, intel_microcode_row_,
         root_device_row_, root_fstype_row_, fstab_file_row_},
        [this]
        {
            const std::string &book_version = book_kernel_version();
            Elements rows = {heading("Kernel Version"), kernel_version_row_->Render(),
                             kernel_headers_row_->Render(),
                             note(book_version.empty()
                                      ? "The base book's kernel version is unknown."
                                      : "The base book builds Linux " + book_version + ".")};
            rows.push_back(heading("Kernel Configuration"));
            rows.push_back(kernel_config_row_->Render());
            if (!kernel_config_.empty())
            {
                std::error_code error;
                const bool exists = std::filesystem::is_regular_file(kernel_config_, error);
                rows.push_back(text(exists ? "  The kernel .config file exists."
                                           : "  Warning: the kernel .config file does not exist.") |
                               color(exists ? Color::Green : Color::Red));
            }
            rows.push_back(kernel_package_options_checkbox_->Render());
            rows.push_back(note("The options the selected packages' \"Kernel Configuration\" "
                                "sections ask for are set after the .config above (Settings -> "
                                "Kernel Options of Packages lists them). Plan again after a "
                                "change."));
            rows.push_back(heading("Kernel Firmware"));
            rows.push_back(firmware_revision_row_->Render());
            rows.push_back(intel_microcode_row_->Render());
            rows.push_back(note("Files the kernel .config builds in (CONFIG_EXTRA_FIRMWARE) come "
                                "from these revisions and are checked by SHA-256. The newest "
                                "release is looked up at each build."));
            rows.push_back(heading("Root Filesystem"));
            rows.push_back(root_device_row_->Render());
            rows.push_back(root_fstype_row_->Render());
            rows.push_back(fstab_file_row_->Render());
            rows.push_back(note(fstab_file_.empty()
                                    ? "/etc/fstab is generated from the root device and type."
                                    : "This file replaces the generated /etc/fstab."));
            return rows;
        });
}

/// @brief Creates the jobs, tests, optimization, and kept build tree page.
///
/// @return Build & Optimization page.
/// @throws None.
Component ConfigMenu::Session::make_build_page()
{
    const auto custom_preset = [this]
    {
        return custom_optimization_selected();
    };
    return make_settings_page(
        7, "Build & Optimization",
        {jobs_row_, toggle_adaptive_jobs_,
         Maybe(memory_reserve_row_, [this] { return config_.adaptive_jobs; }), test_level_selector_,
         optimization_preset_selector_, Maybe(optimization_cflags_row_, custom_preset),
         Maybe(optimization_cxxflags_row_, custom_preset),
         Maybe(optimization_ldflags_row_, custom_preset),
         Maybe(optimization_rustflags_row_, custom_preset), build_tree_selector_,
         Maybe(build_tree_dir_row_, [this] { return uses_fast_disk(); }), keep_build_trees_row_},
        [this]
        {
            Elements rows = {heading("Compilation & Testing"), jobs_row_->Render(),
                             toggle_adaptive_jobs_->Render()};
            if (config_.adaptive_jobs)
            {
                rows.push_back(memory_reserve_row_->Render());
                rows.push_back(note("Parallel jobs is the upper limit; each package gets what "
                                    "fits in the free memory when it starts."));
            }
            rows.push_back(test_level_selector_->Render());
            rows.push_back(heading("Optimization"));
            rows.push_back(optimization_preset_selector_->Render());
            if (custom_optimization_selected())
            {
                rows.push_back(optimization_cflags_row_->Render());
                rows.push_back(optimization_cxxflags_row_->Render());
                rows.push_back(optimization_ldflags_row_->Render());
                rows.push_back(optimization_rustflags_row_->Render());
            }
            if (const std::string cpu_note = cpu_optimization_note(
                    cpu_presets_.catalog.find(target_cpu_), selected_optimization_preset());
                !cpu_note.empty())
            {
                rows.push_back(cpu_note.starts_with("⚠") ? note(cpu_note) | color(Color::Yellow)
                                                         : note(cpu_note));
            }
            rows.push_back(note("Flags apply only to chroot packages not in opt_blacklist.toml."));
            rows.push_back(heading("Build Trees"));
            rows.push_back(build_tree_selector_->Render());
            if (uses_fast_disk())
                rows.push_back(build_tree_dir_row_->Render());
            if (config_.build_tree_placement != "sources")
                rows.push_back(note("Trees outside the sources directory keep their "
                                    "/sources/<name> path in the sandbox; a slow or USB target "
                                    "only receives the installed files."));
            rows.push_back(keep_build_trees_row_->Render());
            rows.push_back(note("Kept trees move to /usr/src after a successful build; the "
                                "kernel's /lib/modules/<version>/build link points there."));
            return rows;
        });
}

/// @brief Creates the source cache and download page.
///
/// @return Sources & Downloads page.
/// @throws None.
Component ConfigMenu::Session::make_sources_page()
{
    return make_settings_page(
        8, "Sources & Downloads",
        {cache_dir_row_, source_cache_dir_row_, download_retries_row_, download_timeout_row_},
        [this]
        {
            return Elements{heading("Source Caches"),        cache_dir_row_->Render(),
                            source_cache_dir_row_->Render(), heading("Downloads"),
                            download_retries_row_->Render(), download_timeout_row_->Render()};
        });
}

/// @brief Creates the file tracking, cleanup, packaging, and snapshot page.
///
/// @return Outputs & Packaging page.
/// @throws None.
Component ConfigMenu::Session::make_outputs_page()
{
    return make_settings_page(
        9, "Outputs & Packaging",
        {toggle_track_files_, Maybe(track_method_selector_, [this] { return config_.track_files; }),
         toggle_del_la_files_, toggle_strip_binaries_, package_format_selector_,
         Maybe(package_dir_row_, [this] { return selected_package_format_ != 0; }),
         toggle_save_temp_system_,
         Maybe(temp_system_output_row_, [this] { return config_.save_temp_system; })},
        [this]
        {
            Elements rows = {heading("Installed Files"), toggle_track_files_->Render()};
            if (config_.track_files)
            {
                rows.push_back(track_method_selector_->Render());
            }
            rows.push_back(toggle_del_la_files_->Render());
            rows.push_back(toggle_strip_binaries_->Render());
            rows.push_back(heading("Binary Packages"));
            rows.push_back(package_format_selector_->Render());
            if (selected_package_format_ != 0)
            {
                rows.push_back(package_dir_row_->Render());
            }
            rows.push_back(heading("Snapshots"));
            rows.push_back(toggle_save_temp_system_->Render());
            if (config_.save_temp_system)
            {
                rows.push_back(temp_system_output_row_->Render());
            }
            return rows;
        });
}

/// @brief Creates the output, boot, partition, and initramfs image page.
///
/// @return Disk Image page.
/// @throws None.
Component ConfigMenu::Session::make_image_page()
{
    return make_settings_page(
        10, "Disk Image",
        {image_output_row_, image_format_selector_, image_size_row_, image_boot_selector_,
         image_esp_size_row_, image_initramfs_checkbox_, image_cmdline_row_},
        [this]
        {
            return Elements{heading("Output & Format"),       image_output_row_->Render(),
                            image_format_selector_->Render(), image_size_row_->Render(),
                            heading("Boot & Partitions"),     image_boot_selector_->Render(),
                            image_esp_size_row_->Render(),    image_initramfs_checkbox_->Render(),
                            image_cmdline_row_->Render()};
        });
}

/// @brief Creates the page of the book placeholders the selected packages ask for.
///
/// @details The rows are rebuilt by refresh_placeholder_settings() whenever
/// the page is opened from the Settings Main Menu.
///
/// @return Book Placeholders page.
/// @throws None.
Component ConfigMenu::Session::make_placeholders_page()
{
    return make_settings_page(
        kPlaceholderSettingsPage, "Book Placeholders", {placeholder_rows_container_},
        [this]
        {
            Elements rows = {heading("Values the Books Ask For")};
            if (placeholder_settings_.empty())
            {
                rows.push_back(note("The selected packages ask for no placeholder values."));
                return rows;
            }
            for (std::size_t index = 0; index < placeholder_settings_.size(); ++index)
            {
                const PlaceholderSetting &setting = placeholder_settings_[index];
                rows.push_back(placeholder_rows_[index]->Render());
                std::string used_by = "Used by " + join_comma_list(setting.packages);
                std::vector<std::string> other_spellings;
                for (const std::string &spelling : setting.spellings)
                {
                    if (spelling != setting.key)
                    {
                        other_spellings.push_back(spelling);
                    }
                }
                if (!other_spellings.empty())
                {
                    used_by += " (written " + join_comma_list(other_spellings) + ")";
                }
                rows.push_back(note(used_by));
            }
            rows.push_back(note("Commands with a placeholder that has no value stay out of the "
                                "build. Generate the plan again after changing values.") |
                           color(Color::Yellow));
            return rows;
        });
}

/// @brief Creates the Kernel Options of Packages page: the switch, the merged list, and details.
///
/// @details The list (refreshed by refresh_kernel_options() when the page
/// opens) has one row per symbol with the asking packages; the lines below it
/// describe the focused row.
///
/// @return Kernel Options of Packages page.
/// @throws None.
Component ConfigMenu::Session::make_kernel_options_page()
{
    return make_settings_page(
        kKernelOptionsSettingsPage, "Kernel Options of Packages",
        {kernel_options_page_checkbox_, kernel_option_menu_},
        [this]
        {
            Elements rows = {heading("Kernel Build"), kernel_options_page_checkbox_->Render()};
            rows.push_back(
                note(config_.kernel_package_options
                         ? "plan gives the kernel build these settings: it sets them with "
                           "scripts/config after the .config and runs make olddefconfig. "
                           "Optional ones and values are left to you."
                         : "Off: the kernel is built from the .config (or defconfig) alone. "
                           "`alfs-builder kernel-options --fragment` writes the list as a "
                           "Kconfig fragment.") |
                color(config_.kernel_package_options ? Color::Green : Color::Yellow));
            if (kernel_requirements_.empty())
            {
                rows.push_back(heading("Requested Options"));
                rows.push_back(note("The selected packages ask for no kernel options."));
                return rows;
            }
            rows.push_back(
                heading("Requested Options (" + std::to_string(kernel_requirements_.size()) + ")"));
            // On a tall terminal the list takes every row the others leave (the page does not
            // scroll as a whole); on a short one the page scrolls and the list keeps 15 rows.
            Element list = kernel_option_menu_->Render() | vscroll_indicator | frame;
            rows.push_back(fills_screen() ? std::move(list) | yflex_shrink
                                          : std::move(list) | size(HEIGHT, LESS_THAN, 16));
            const auto index = static_cast<std::size_t>(kernel_option_index_);
            if (index < kernel_requirements_.size())
            {
                rows.push_back(heading("CONFIG_" + kernel_requirements_[index].symbol));
                for (const std::string &line : kernel_option_details(kernel_requirements_[index]))
                {
                    rows.push_back(note(line));
                }
            }
            return rows;
        },
        true);
}
} // namespace alfs::tui
