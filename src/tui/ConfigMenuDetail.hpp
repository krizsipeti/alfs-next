#pragma once
// Internal to src/tui: shared by the ConfigMenu*.cpp files only.
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/tui/ConfigMenu.hpp"
#include "alfs/tui/CpuPresetChoices.hpp"
#include "alfs/tui/CpuPresetPicker.hpp"
#include "alfs/tui/CustomPackageInfo.hpp"
#include "alfs/tui/FirmwarePicker.hpp"
#include "alfs/tui/KernelOptionList.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include "alfs/tui/PlaceholderSettings.hpp"
#include "alfs/tui/RevisionPicker.hpp"
#include "alfs/tui/UserSettings.hpp"
#include "alfs/tui/ValueSetting.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/terminal.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace alfs::tui
{
class CommandsPage;

namespace detail
{
/// @brief Picks a theme colour for the terminal's colour depth.
///
/// On terminals with fewer than 256 colours (such as the Linux console, `TERM=linux`) FTXUI would
/// map the RGB value to the nearest of 16 colours on its own, which turns every blue of the theme
/// into the same cyan; there the hand-picked 16-colour @p fallback is used instead.
/// @param red Red component of the 256-colour and true-colour theme.
/// @param green Green component of the 256-colour and true-colour theme.
/// @param blue Blue component of the 256-colour and true-colour theme.
/// @param fallback Colour of the 16-colour theme.
/// @return The RGB colour, or @p fallback on a 16-colour (or monochrome) terminal.
/// @throws None.
inline ftxui::Color mc_theme_color(std::uint8_t red, std::uint8_t green, std::uint8_t blue,
                                   ftxui::Color::Palette16 fallback)
{
    if (ftxui::Terminal::ColorSupport() < ftxui::Terminal::Color::Palette256)
    {
        return {fallback};
    }
    return ftxui::Color::RGB(red, green, blue);
}

/// @brief Midnight Commander style panel blue.
inline const ftxui::Color kMcBlue = mc_theme_color(24, 68, 156, ftxui::Color::Blue);
/// @brief Highlight cyan of focused rows and the top bar.
inline const ftxui::Color kMcCyan = mc_theme_color(0, 170, 170, ftxui::Color::Cyan);
/// @brief Background of the active book tab and the filter banner (black on 16 colours, so it
/// stands out from the cyan top bar).
inline const ftxui::Color kMcActiveTab = mc_theme_color(0, 115, 115, ftxui::Color::Black);
/// @brief Frame and separator colour.
inline const ftxui::Color kMcBorder = mc_theme_color(135, 215, 255, ftxui::Color::CyanLight);
/// @brief Background of buttons and editable fields (black on 16 colours, so it stands out from
/// the blue panel and the cyan focus).
inline const ftxui::Color kMcInput = mc_theme_color(16, 48, 116, ftxui::Color::Black);
/// @brief Background of unfocused text inputs (black on 16 colours: the focused one turns blue).
inline const ftxui::Color kMcInputRecessed = mc_theme_color(14, 42, 102, ftxui::Color::Black);
/// @brief Light cyan used for secondary text.
inline const ftxui::Color kMcLightCyan = mc_theme_color(175, 238, 255, ftxui::Color::CyanLight);
/// @brief Panel background decorator.
inline const ftxui::Decorator kMcPanelBackground = ftxui::bgcolor(kMcBlue);
/// @brief Light frame decorator of the pages.
inline const ftxui::Decorator kMcFrame = ftxui::borderStyled(ftxui::LIGHT, kMcBorder);
/// @brief One-based settings page number of the Book Placeholders page.
inline constexpr int kPlaceholderSettingsPage = 11;
/// @brief One-based settings page number of the Users & Passwords page.
inline constexpr int kUsersSettingsPage = 12;
/// @brief One-based settings page number of the Kernel Options page.
inline constexpr int kKernelOptionsSettingsPage = 13;
/// @brief Number of settings pages (without the Settings Main Menu).
inline constexpr std::size_t kSettingsPageCount = 13;
/// @brief Top navigation index of the Settings tab, right after the book tabs.
inline constexpr int kSettingsTab = static_cast<int>(kBookTabCount);
/// @brief Top navigation index of the Commands tab, after Settings.
inline constexpr int kCommandsTab = kSettingsTab + 1;
/// @brief `active_main_page_` of the Commands tab (0 browser, 1 settings).
inline constexpr int kCommandsMainPage = 2;

/// @brief Describes how one dependency reference relates to the current selection.
struct DependencyStatus
{
    /// @brief Four-character marker such as `[X] `, `[D] `, `[ ] `, or `[?] `.
    std::string marker;
    /// @brief Resolved node ID, or the raw reference when unresolved.
    std::string label;
    /// @brief Display colour that matches the package list styling.
    ftxui::Color color = ftxui::Color::White;
};

/// @brief Formats an SBU estimate with one decimal place.
/// @param estimate Estimated Standard Build Units.
/// @return One-decimal SBU estimate.
/// @throws None.
std::string format_sbu_estimate(double estimate);

/// @brief Formats a megabyte estimate using MB or GB display units.
/// @param estimate_mb Disk-space estimate in megabytes.
/// @return One-decimal MB or two-decimal GB representation.
/// @throws None.
std::string format_disk_estimate(double estimate_mb);

/// @brief Resolves a dependency reference and classifies its selection state.
/// @param browser Current package selection and dependency-closure state.
/// @param reference Raw dependency reference from the book.
/// @param source Package that declares the dependency.
/// @return Marker, resolved label, and colour for the inspector.
/// @throws None.
DependencyStatus classify_dependency(const PackageBrowserState &browser,
                                     const std::string &reference, const core::PackageNode &source);

/// @brief Builds readable package metadata and dependency details for the info overlay.
/// @param browser Current package selection and dependency-closure state.
/// @param package Package whose symbol and source details are displayed.
/// @return Scrollable lines describing the package and its dependencies.
/// @throws None.
std::vector<std::string> format_package_info_lines(const PackageBrowserState &browser,
                                                   const core::PackageNode &package);

/// @brief Builds the details of one member of a grouped package.
/// @param browser Current package selection and dependency-closure state.
/// @param group Grouped package.
/// @param group_index Index of @p group in the loaded packages.
/// @param member_index Index of the member within the group.
/// @return Lines describing the member.
/// @throws None.
std::vector<std::string> format_member_info_lines(const PackageBrowserState &browser,
                                                  const core::PackageNode &group,
                                                  std::size_t group_package_index,
                                                  std::size_t member_index);

/// @brief Renders a menu entry in the Midnight Commander style.
/// @param state Entry label, focus, and activity.
/// @return Styled entry.
/// @throws None.
ftxui::Element mc_menu_entry(const ftxui::EntryState &state);

/// @brief Renders one tab of the top navigation bar.
/// @param state Tab label, focus, and activity.
/// @return Styled tab.
/// @throws None.
ftxui::Element mc_book_tab(const ftxui::EntryState &state);

/// @brief Renders the row above or below a scrolled list.
/// @param active Whether more entries exist in that direction.
/// @param arrows Arrow glyphs shown when active.
/// @return Indicator row.
/// @throws None.
ftxui::Element render_scroll_indicator(bool active, std::string_view arrows);

/// @brief Wraps a line at word boundaries.
/// @param line Text to wrap.
/// @param width Maximum row width in columns.
/// @return Wrapped rows.
/// @throws None.
std::vector<std::string> wrap_text_rows(std::string_view line, int width);

/// @brief Renders a line wrapped at word boundaries.
/// @param line Text to wrap.
/// @param width Maximum row width in columns.
/// @return Vertical box of the wrapped rows.
/// @throws None.
ftxui::Element wrapped_text(std::string_view line, int width);

/// @brief Renders the key-hint bar.
/// @param hints Key and description pairs.
/// @return Hint row.
/// @throws None.
ftxui::Element render_key_hints(const std::vector<std::pair<std::string, std::string>> &hints);

/// @brief Returns the style of text inputs.
/// @return Input options.
/// @throws None.
ftxui::InputOption mc_input_option();

/// @brief Returns the style of selector rows.
/// @return Button options.
/// @throws None.
ftxui::ButtonOption mc_selector_option();

/// @brief Returns the style of checkboxes.
/// @return Checkbox options.
/// @throws None.
ftxui::CheckboxOption mc_checkbox_option();

/// @brief Returns the style of the Save and Cancel buttons.
/// @return Button options.
/// @throws None.
ftxui::ButtonOption mc_action_button_option();

/// @brief Finds the zero-based choice index or uses the first option as fallback.
/// @param choices Ordered canonical choice values.
/// @param selected Currently configured value.
/// @return Matching choice index, or zero when no match exists.
/// @throws None.
int find_choice_index(const std::vector<std::string> &choices, std::string_view selected);

/// @brief Returns a selector's fixed-width row text for the current choice.
/// @param label Setting name shown before the value.
/// @param value Human-readable selected option.
/// @return Compact single-line selector content.
/// @throws None.
std::string format_selector_row(std::string_view label, std::string_view value);

/// @brief Joins list entries with ", " for a text input.
/// @param values Entries.
/// @return Comma-separated text.
/// @throws None.
std::string join_comma_list(const std::vector<std::string> &values);

/// @brief Splits comma- or space-separated text into trimmed, non-empty entries.
/// @param text Input text.
/// @return Entries in order.
/// @throws None.
std::vector<std::string> split_comma_list(std::string_view text);

/// @brief Renders a value row: the label and the value, or "(empty text)" when unset.
/// @param setting Row setting.
/// @param focused Whether the row has focus.
/// @return Row element.
/// @throws None.
[[nodiscard]] ftxui::Element render_value_row(const ValueSetting &setting, bool focused);

/// @brief Numeric settings parsed while saving.
struct ParsedNumbers
{
    int jobs = 0;
    std::uint64_t esp_size_mb = 0;
    int download_retries = 0;
    int memory_reserve_mb = 0;
    int download_timeout = 0;
    int console_loglevel = 0;
};

} // namespace detail

/// @brief One configurator session: edited values, components, and screen state.
///
/// @details The constructor builds the components in phases (choice dialog,
/// profile controls, package pages, navigation, settings controls and
/// pages, layout); `run` renders through `render` and dispatches keys
/// through `handle_event` until the user saves or cancels.
class ConfigMenu::Session
{
public:
    /// @brief Builds every component for the given configuration.
    /// @param config Configuration edited by the user.
    /// @param available_packages Parsed packages available for selection.
    /// @param placeholder_rules Aliases and defaults of book placeholders.
    /// @param load_base_book Re-parses the base book when the base system changes.
    /// @param config_path Path of the loaded `distro.toml`, for the Commands tab.
    /// @throws None.
    Session(core::DistroConfig &config, const std::vector<core::PackageNode> &available_packages,
            const core::PlaceholderRules &placeholder_rules, BaseBookLoader load_base_book,
            std::string config_path);

    /// @brief Sets the loader `books_fetched` uses to re-parse every book.
    /// @param load_all_books Loader; empty reloads only the base book.
    /// @throws None.
    void set_all_books_loader(BaseBookLoader load_all_books);

    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    Session(Session &&) = delete;
    Session &operator=(Session &&) = delete;
    ~Session() = default;

    /// @brief Runs the interactive loop.
    /// @return True when the user saved the configuration.
    /// @throws None.
    bool run();

private:
    // Construction phases (ConfigMenu.cpp, ConfigMenuSettings.cpp, ConfigMenuBrowser.cpp).
    void build_selection_modal();
    void make_choice_selector(std::string title, std::string label, std::vector<std::string> values,
                              std::vector<std::string> display_values,
                              std::vector<std::string> descriptions, int &selected,
                              std::string &row_text, std::function<void(int)> on_selected,
                              ftxui::Component &selector, std::function<bool()> enabled = {});
    void apply_selection_modal_choice();
    void close_selection_modal();
    void build_profile_controls();
    void build_search_box();
    ftxui::Components build_package_pages();
    ftxui::Component make_package_page(std::size_t book_index);
    void activate_package_entry(std::size_t book_index);
    bool toggle_package_entry(std::size_t book_index);
    void build_navigation();
    void activate_top_tab();
    void build_settings_menu();
    void focus_settings_main_menu();
    void build_system_controls();
    void build_book_revision_controls();
    void build_network_controls();
    void build_kernel_controls();
    const std::string &book_kernel_version();
    [[nodiscard]] std::string kernel_lock_status() const;
    void build_build_controls();
    void build_source_controls();
    void build_output_controls();
    void build_console_controls();
    void build_optimization_controls();
    void apply_optimization_preset();
    /// @brief Names the selected optimization preset.
    /// @return `none`, `safe`, `aggressive`, `native`, or `custom`; empty when the selection
    ///         is out of range.
    /// @throws None.
    [[nodiscard]] std::string_view selected_optimization_preset() const;
    /// @brief Tells whether the selected optimization preset is `custom`.
    /// @return True when the flag rows are edited by hand.
    /// @throws None.
    [[nodiscard]] bool custom_optimization_selected() const;
    void build_target_cpu_controls();
    void apply_target_cpu();
    void reload_cpu_presets();

    // Target CPU picker (ConfigMenuCpuPicker.cpp).
    ftxui::Component make_target_cpu_row();
    void open_cpu_picker(const ftxui::Component &trigger);
    void apply_cpu_pick();
    void close_cpu_picker();
    bool handle_cpu_picker(const ftxui::Event &event);
    bool move_cpu_picker(const ftxui::Event &event);
    [[nodiscard]] CpuDetailContext cpu_detail_context() const;
    ftxui::Element render_cpu_picker(ftxui::Element base_ui);
    ftxui::Element render_cpu_picker_status() const;
    void build_settings_back_menus();
    void build_image_controls();
    void build_placeholder_controls();
    void refresh_placeholder_settings();
    [[nodiscard]] core::DistroConfig edited_system_config() const;
    void build_settings_pages();
    ftxui::Component make_settings_main_page();
    ftxui::Component make_profile_page();
    ftxui::Component make_dependencies_page();
    ftxui::Component make_identity_page();
    ftxui::Component make_console_page();
    ftxui::Component make_network_page();
    ftxui::Component make_kernel_page();
    ftxui::Component make_build_page();
    /// @brief Tells whether the build tree placement uses the fast disk directory.
    /// @return True for `auto` and `disk`.
    /// @throws None.
    [[nodiscard]] bool uses_fast_disk() const
    {
        return config_.build_tree_placement == "auto" || config_.build_tree_placement == "disk";
    }
    ftxui::Component make_sources_page();
    ftxui::Component make_outputs_page();
    ftxui::Component make_image_page();
    ftxui::Component make_placeholders_page();

    // Kernel Options page (ConfigMenuKernelOptions.cpp).
    void build_kernel_option_controls();
    void refresh_kernel_options();
    ftxui::Component make_kernel_options_page();

    // Users & Passwords page (ConfigMenuUsers.cpp).
    void build_user_controls();
    void rebuild_user_rows(int focus_user);
    void add_user();
    void remove_user(std::size_t index);
    [[nodiscard]] std::vector<UserEdit> user_edit_values() const;
    bool validate_account_settings();
    void apply_account_settings();
    ftxui::Component make_users_page();
    ftxui::Component make_settings_page(int page, std::string title, ftxui::Components rows,
                                        std::function<ftxui::Elements()> render_rows,
                                        bool fill_height = false);

    // Value rows and their dialogs (ConfigMenuEdit.cpp).
    ftxui::Component make_value_setting(ValueSetting setting);
    void open_value_setting(const std::shared_ptr<ValueSetting> &setting,
                            const ftxui::Component &trigger);
    void apply_value_choice(const std::shared_ptr<ValueSetting> &setting,
                            const ftxui::Component &trigger,
                            const std::vector<ValueChoice> &choices, int index);
    void open_text_modal(const std::shared_ptr<ValueSetting> &setting,
                         const ftxui::Component &trigger);
    void apply_text_modal();
    void close_text_modal();
    [[nodiscard]] ftxui::Component text_modal_field() const;
    void wipe_text_modal_secret();
    void apply_secret_text_modal(const std::shared_ptr<ValueSetting> &setting);
    void build_text_modal();
    bool handle_text_modal(const ftxui::Event &event);
    ftxui::Element render_text_dialog(ftxui::Element base_ui);
    void build_layout();
    ftxui::Component build_commands_page();

    // Book revision picker (ConfigMenuRevision.cpp).
    ftxui::Component make_revision_row(std::size_t book);
    [[nodiscard]] std::string revision_row_status(std::size_t book);
    void open_revision_picker(std::size_t book, const ftxui::Component &trigger);
    void show_revision_types(bool keep_selection);
    void apply_revision_type(int index);
    bool store_revision(const std::string &value);
    void open_revision_custom();
    void open_revision_list(parser::RevisionRefKind kind);
    void load_revision_refs();
    void apply_revision_row();
    void close_revision_list(bool back_to_types);
    bool handle_revision_list(const ftxui::Event &event);
    bool move_revision_selection(const ftxui::Event &event);
    ftxui::Element render_revision_list(ftxui::Element base_ui);
    void start_revision_fetch();
    void finish_revision_fetch(std::size_t book, const std::string &error);
    ftxui::Component make_firmware_row(runner::FirmwareRepo repo);
    void open_firmware_picker(runner::FirmwareRepo repo, const ftxui::Component &trigger);
    void show_firmware_picker(bool keep_selection);
    void apply_firmware_pick(int index);
    void open_firmware_custom();
    void start_firmware_listing(runner::FirmwareRepo repo);
    void finish_firmware_listing(runner::FirmwareRepo repo,
                                 std::optional<std::vector<runner::FirmwareRef>> refs,
                                 const std::string &error);
    std::string &firmware_revision_value(runner::FirmwareRepo repo);

    /// @brief Returns the upstream state of the custom packages, reading the custom packages
    ///        file and its lock when the cache is empty or names another file.
    /// @return The information of the configured file.
    /// @throws std::bad_alloc If memory runs out.
    [[nodiscard]] const CustomPackageInfoSet &custom_package_info() const;
    /// @brief Adds the upstream lines of a custom package to the inspector.
    /// @param lines Lines to extend.
    /// @param pkg Custom package node.
    /// @param text_width Usable text width in columns.
    /// @throws std::bad_alloc If memory runs out.
    void append_custom_package_lines(ftxui::Elements &lines, const core::PackageNode &pkg,
                                     int text_width) const;
    // Package browser rendering (ConfigMenuBrowser.cpp).
    ftxui::Element render_package_page(std::size_t book_index,
                                       const ftxui::Component &package_menu);
    ftxui::Element render_package_list(std::size_t book_index,
                                       const ftxui::Component &package_menu);
    ftxui::Element render_inspector(std::size_t book_index);
    ftxui::Elements inspector_lines(std::size_t book_index, int text_width) const;
    void append_folder_lines(ftxui::Elements &lines, const PackageMenuEntry &entry) const;
    void append_package_lines(ftxui::Elements &lines, const PackageMenuEntry &entry,
                              int text_width) const;
    ftxui::Element package_selection_line(const core::PackageNode &pkg, std::size_t package_index,
                                          int text_width) const;
    void append_dependency_group(ftxui::Elements &lines, const core::PackageNode &pkg,
                                 std::string_view title,
                                 const std::vector<std::string> &dependencies, bool show_when_empty,
                                 int text_width) const;
    ftxui::Element render_package_browser();

    // Screen rendering and key handling (ConfigMenuScreen.cpp).
    ftxui::Element render();
    ftxui::Element render_too_small(const ftxui::Dimensions &screen_size) const;
    ftxui::Element render_base_ui(const ftxui::Dimensions &screen_size);
    static ftxui::Element render_quit_dialog(ftxui::Element base_ui);
    ftxui::Element render_search_dialog(ftxui::Element base_ui);
    ftxui::Element render_selection_dialog(ftxui::Element base_ui);
    ftxui::Element render_details_view(ftxui::Element base_ui);
    std::string status_summary(int width) const;
    [[nodiscard]] bool info_pane_visible() const;
    [[nodiscard]] bool text_input_focused() const;
    bool handle_event(const ftxui::Event &event);
    bool handle_dialog_event(const ftxui::Event &event);
    bool handle_commands_event(const ftxui::Event &event);
    bool handle_quit_confirm(const ftxui::Event &event);
    bool handle_selection_modal(const ftxui::Event &event);
    bool handle_search_modal(const ftxui::Event &event);
    bool handle_details_view(const ftxui::Event &event);
    bool handle_settings_back();
    void handle_browser_escape();
    bool handle_browser_backspace(const ftxui::Event &event);
    int requested_tab(const ftxui::Event &event) const;
    void switch_to_tab(int tab);
    bool open_details();
    bool handle_browser_key(const ftxui::Event &event);
    bool handle_browser_toggles(const ftxui::Event &event);
    bool handle_folder_arrows(const ftxui::Event &event);

    // Saving (ConfigMenuSave.cpp).
    bool save_configuration();
    bool validate_build_settings(std::uint64_t &esp_size_mb);
    bool validate_selection_settings(int &jobs);
    bool validate_target_cpu();
    [[nodiscard]] std::string edited_profile() const;
    bool validate_system_settings(detail::ParsedNumbers &numbers);
    void apply_settings(const detail::ParsedNumbers &numbers);
    void apply_system_settings(const detail::ParsedNumbers &numbers);
    void apply_placeholder_settings();
    [[nodiscard]] core::BookSource selected_base_book() const;
    void reload_base_book(bool force = false);
    std::optional<std::string> apply_edits_for_command();
    std::optional<std::string> save_config_for_command();
    void books_fetched();
    std::optional<std::string>
    save_command_defaults(const std::vector<std::pair<std::string, std::string>> &settings);
    bool set_command_setting(const std::string &key, const std::string &value);
    static bool set_choice_value(const std::vector<std::string> &values,
                                 const std::vector<std::string> &display_values,
                                 std::string_view label, const std::string &value, int &selected,
                                 std::string &row_text);
    [[nodiscard]] core::DistroConfig book_probe_config() const;
    [[nodiscard]] std::string book_header(int book_index) const;
    void save_and_exit();
    void save_without_exit();
    bool handle_navigation_key(const ftxui::Event &event);
    void cancel_and_exit();

    core::DistroConfig &config_;
    /// @brief Packages of every loaded book; the base-book part is replaced on an LFS/MLFS switch.
    std::vector<core::PackageNode> available_packages_;
    const core::PlaceholderRules &placeholder_rules_;
    /// @brief Parses the base book of a profile; may be empty (tests).
    BaseBookLoader load_base_book_;
    /// @brief Re-parses every configured book after `fetch`; empty reloads only the base book.
    BaseBookLoader load_all_books_;
    /// @brief Why the last base-book reload failed; empty after a successful load.
    std::string base_book_error_;
    /// @brief Upstream state of the custom packages, read on first use by the inspector and
    ///        dropped when the packages reload (custom_package_info()); a cache of what the
    ///        files say, so the const inspector may fill it.
    mutable std::optional<CustomPackageInfoSet> custom_info_;
    /// @brief The custom packages file #custom_info_ was read from.
    mutable std::string custom_info_file_;
    ftxui::ScreenInteractive screen_ = ftxui::ScreenInteractive::Fullscreen();
    bool saved_ = false;
    /// @brief Runs "Fetch now"; declared after screen_ so it is joined first.
    std::jthread revision_fetch_thread_;
    /// @brief List the branches and tags of linux-firmware and Intel microcode; joined first too.
    std::array<std::jthread, 2> firmware_listing_threads_;

    // Screen state.
    /// @brief The inspector follows the terminal width (shown from 100 columns)
    ///        until the user toggles it with `i`/F9; from then on the choice sticks.
    bool show_info_pane_ = true;
    bool info_pane_auto_ = true;
    /// @brief Wrapped row count of the full-screen package details view.
    std::size_t symbol_info_row_count_ = 0;
    /// @brief Inspector pane scrolling state (rows), reset when the focus moves.
    int inspector_scroll_ = 0;
    int inspector_max_scroll_ = 0;
    std::string inspector_scroll_key_;
    ftxui::Box inspector_view_box_{};
    bool show_symbol_info_ = false;
    bool show_search_modal_ = false;
    bool show_quit_confirm_ = false;
    std::vector<std::string> symbol_info_lines_;
    std::size_t symbol_info_scroll_ = 0;
    std::string config_error_;
    /// @brief Short confirmation shown in a green banner until the next key (Ctrl+S).
    std::string notice_;

    // Edited text values, copied into the configuration on save.
    std::string distro_name_ = config_.name;
    std::string target_arch_ = config_.target_arch;
    /// @brief `[distro].target_cpu`; empty for the generic processor of the architecture.
    std::string target_cpu_ = config_.target_cpu;
    /// @brief `[distro].cpu_preset_paths` as a comma-separated list.
    std::string cpu_preset_paths_text_ = detail::join_comma_list(config_.cpu_preset_paths);
    /// @brief Presets of the Target CPU row; reloaded when the preset paths change.
    MenuCpuPresets cpu_presets_ = load_menu_cpu_presets(config_.cpu_preset_paths);
    std::string jobs_text_ = std::to_string(config_.jobs);
    std::string memory_reserve_text_ = std::to_string(config_.memory_reserve_mb);
    std::string cache_dir_ = config_.cache_dir;
    std::string source_cache_dir_ = config_.source_cache_dir;
    std::string build_tree_dir_ = config_.build_tree_dir;
    std::string download_retries_text_ = std::to_string(config_.download_retries);
    std::string download_timeout_text_ = std::to_string(config_.download_timeout);
    std::string keep_build_trees_text_ = detail::join_comma_list(config_.keep_build_trees);
    std::string image_output_ = config_.image_output;
    std::string image_size_ = config_.image_size;
    std::string image_kernel_cmdline_ = config_.image_kernel_cmdline;
    bool image_generate_initramfs_ = config_.image_generate_initramfs;
    const core::OptimizationFlags initial_optimization_ =
        menu_optimization_flags(config_, cpu_presets_.catalog);
    std::string optimization_cflags_ = initial_optimization_.cflags;
    std::string optimization_cxxflags_ = initial_optimization_.cxxflags;
    std::string optimization_ldflags_ = initial_optimization_.ldflags;
    std::string optimization_rustflags_ = initial_optimization_.rustflags;
    std::string hostname_ = config_.hostname;
    std::string timezone_ = config_.timezone;
    std::string locale_ = config_.locale;
    std::string keymap_ = config_.keymap;
    std::string console_font_ = config_.console_font;
    // 0 (the kernel default) is shown as an unset value.
    std::string console_loglevel_text_ =
        config_.console_loglevel == 0 ? "" : std::to_string(config_.console_loglevel);
    std::string package_dir_ = config_.package_dir;
    std::string temp_system_output_ = config_.temp_system_output;
    std::string fstab_file_ = config_.fstab_file;
    std::string secondary_dns_server_ = config_.secondary_dns_server;
    std::string paper_size_ = config_.paper_size;
    std::string kernel_config_ = config_.kernel_config;
    std::string kernel_version_ = config_.kernel_version;
    std::string kernel_headers_ = config_.kernel_headers;
    /// @brief `[firmware].revision` and `intel_microcode_revision`; empty for the newest release.
    std::string firmware_revision_ = config_.firmware.revision;
    std::string intel_microcode_revision_ = config_.firmware.intel_microcode_revision;
    /// @brief Listing state of linux-firmware (0) and Intel microcode (1).
    std::array<FirmwareRefState, 2> firmware_refs_{};
    /// @brief Repository whose revision list is open, its rows, and the row to refocus.
    runner::FirmwareRepo firmware_picker_repo_ = runner::FirmwareRepo::LinuxFirmware;
    std::vector<FirmwarePickEntry> firmware_pick_entries_;
    bool firmware_picker_open_ = false;
    ftxui::Component firmware_trigger_;
    /// @brief Book directory whose kernel version is cached in book_kernel_version_.
    std::string book_kernel_directory_;
    /// @brief `linux-version` of the base book; empty when unknown.
    std::string book_kernel_version_;
    std::string root_device_ = config_.root_device;
    std::string root_fstype_ = config_.root_fstype;
    std::string network_device_ = config_.network_device;
    std::string ip_address_ = config_.ip_address;
    std::string gateway_ = config_.gateway;
    std::string dns_server_ = config_.dns_server;
    std::string domain_name_ = config_.domain_name;
    std::string custom_file_ = config_.custom_file;
    /// @brief `[books].blfs_overlay` as a comma-separated list.
    std::string blfs_overlay_text_ = detail::join_comma_list(config_.blfs_overlay);
    /// @brief Edited `[books]` revision pins in LFS, MLFS, BLFS, GLFS, SLFS order.
    std::array<std::string, 5> book_revisions_ = {config_.lfs_revision, config_.mlfs_revision,
                                                  config_.blfs_revision, config_.glfs_revision,
                                                  config_.slfs_revision};
    std::string image_esp_size_text_ = std::to_string(config_.image_esp_size_mb);

    // Choice dialog shared by every selector row.
    bool show_selection_modal_ = false;
    std::string selection_modal_title_;
    std::vector<std::string> selection_modal_entries_;
    int selected_selection_modal_entry_ = 0;
    ftxui::Component selection_modal_trigger_;
    std::function<void(int)> selection_modal_apply_;
    ftxui::Component selection_modal_events_;

    // Choice values, labels, and descriptions.
    const ProfileComponents initial_profile_ = decompose_profile(config_.profile);
    const std::vector<std::string> base_system_values_ = {"lfs", "mlfs"};
    const std::vector<std::string> base_system_labels_ = {"LFS (64-bit)", "MLFS (multilib)"};
    const std::vector<std::string> base_system_descriptions_ = {
        "Single-library 64-bit base system", "Multilib base system for 32-bit compatibility"};
    const std::vector<std::string> book_focus_values_ = {"base", "blfs", "glfs", "slfs"};
    const std::vector<std::string> book_focus_labels_ = {"Base Only", "BLFS (Beyond LFS)",
                                                         "GLFS (Gaming LFS - requires MLFS)",
                                                         "SLFS (Supplemental LFS)"};
    const std::vector<std::string> book_focus_descriptions_ = {
        "Build only the selected LFS or MLFS base", "Add the Beyond Linux From Scratch book",
        "Gaming-focused book; requires the MLFS base",
        "Add the Supplemental Linux From Scratch book"};
    const std::vector<std::string> init_systems_ = {"systemd", "sysv"};
    const std::vector<std::string> init_system_descriptions_ = {"System and service manager",
                                                                "Classic SysV init scripts"};
    const std::vector<std::string> mta_values_ = {"postfix", "sendmail", "exim", ""};
    // The labels show the flags core::builtin_optimization_flags really uses.
    const std::vector<std::string> optimization_preset_labels_ = {
        core::optimization_preset_label("none"), core::optimization_preset_label("safe"),
        core::optimization_preset_label("aggressive"), core::optimization_preset_label("native"),
        core::optimization_preset_label("custom")};
    const std::vector<std::string> optimization_preset_values_ = {"none", "safe", "aggressive",
                                                                  "native", "custom"};
    const std::vector<std::string> optimization_preset_descriptions_ = {
        "Keep upstream default compiler flags",
        "Conservative optimization; adds the target CPU's flags",
        "Faster code, larger binaries; adds the target CPU's flags",
        "Optimize for the current host processor (not with a target CPU)",
        "Edit CFLAGS, CXXFLAGS, LDFLAGS, and RUSTFLAGS below"};
    const std::vector<std::string> test_level_values_ = {"none", "critical", "all"};
    const std::vector<std::string> test_level_labels_ = {"none", "critical (toolchain)", "all"};
    const std::vector<std::string> test_level_descriptions_ = {
        "Skip package test suites", "Test core LFS/MLFS toolchain packages",
        "Run every package test suite"};
    const std::vector<std::string> build_tree_values_ = {"sources", "auto", "ram", "disk"};
    const std::vector<std::string> build_tree_labels_ = {"sources", "auto", "RAM", "fast disk"};
    const std::vector<std::string> build_tree_descriptions_ = {
        "Extract and build every package in the sources directory",
        "RAM when it fits, else the fast disk when measured faster, else sources",
        "RAM (/dev/shm) when the tree and the jobs fit, else sources",
        "The fast disk directory below when it has room, else sources"};
    const std::vector<std::string> package_formats_ = {"none", "tar.zst", "deb", "pacman"};
    const std::vector<std::string> package_format_descriptions_ = {
        "Do not create binary packages", "Compressed tar package archives", "Debian packages",
        "Pacman packages"};
    const std::vector<std::string> track_methods_ = {"auto", "overlay", "snapshot"};
    const std::vector<std::string> track_method_descriptions_ = {
        "Overlay capture when supported, snapshots otherwise",
        "Capture each package's writes in an overlay (bubblewrap 0.10+)",
        "Compare rootfs snapshots before and after each package"};
    const std::vector<std::string> mta_labels_ = {"postfix", "sendmail", "exim", "none"};
    const std::vector<std::string> mta_descriptions_ = {
        "Postfix mail transfer agent", "Sendmail mail transfer agent", "Exim mail transfer agent",
        "Do not select a mail transfer agent"};
    const std::vector<std::string> locale_set_values_ = {"full", "minimal"};
    const std::vector<std::string> locale_set_labels_ = {"full (every supported locale)",
                                                         "minimal (book list + locale)"};
    const std::vector<std::string> locale_set_descriptions_ = {
        "make localedata/install-locales (slow, complete)",
        "The book's test locales plus the configured locale"};
    const std::vector<std::string> network_modes_ = {"none", "dhcp", "static"};
    const std::vector<std::string> network_mode_labels_ = {"none", "DHCP", "static"};
    const std::vector<std::string> network_mode_descriptions_ = {
        "Write no network configuration", "Address, gateway, and DNS from a DHCP server",
        "Fixed address, gateway, and DNS servers"};
    const std::vector<std::string> image_formats_ = {"raw", "qcow2"};
    const std::vector<std::string> image_format_descriptions_ = {"Raw disk image",
                                                                 "QEMU copy-on-write image"};
    const std::vector<std::string> image_boot_modes_ = {"hybrid", "uefi", "bios"};
    const std::vector<std::string> image_boot_descriptions_ = {
        "UEFI and legacy BIOS boot", "UEFI boot only", "Legacy BIOS boot only"};

    // Current choice of every selector row.
    int selected_base_system_ =
        detail::find_choice_index(base_system_values_, initial_profile_.base_system);
    int selected_book_focus_ =
        detail::find_choice_index(book_focus_values_, initial_profile_.book_focus);
    int selected_init_system_ = config_.init_system == "sysv" ? 1 : 0;
    int selected_mta_ = detail::find_choice_index(mta_values_, config_.mta);
    int selected_optimization_preset_ =
        detail::find_choice_index(optimization_preset_values_, config_.optimize_preset);
    int selected_test_level_ = detail::find_choice_index(test_level_values_, config_.test_level);
    int selected_build_tree_ =
        detail::find_choice_index(build_tree_values_, config_.build_tree_placement);
    int selected_package_format_ =
        detail::find_choice_index(package_formats_, config_.package_format);
    int selected_track_method_ = detail::find_choice_index(track_methods_, config_.track_method);
    int selected_locale_set_ = detail::find_choice_index(locale_set_values_, config_.locale_set);
    int selected_network_mode_ = detail::find_choice_index(network_modes_, config_.network_mode);
    int image_format_index_ = detail::find_choice_index(image_formats_, config_.image_format);
    int image_boot_mode_index_ =
        detail::find_choice_index(image_boot_modes_, config_.image_boot_mode);

    // Selector rows and their texts.
    std::string base_system_selector_text_;
    std::string book_focus_selector_text_;
    std::string init_system_selector_text_;
    std::string mta_selector_text_;
    std::string optimization_selector_text_;
    std::string test_level_selector_text_;
    std::string build_tree_selector_text_;
    std::string package_format_selector_text_;
    std::string track_method_selector_text_;
    std::string locale_set_selector_text_;
    std::string network_mode_selector_text_;
    std::string image_format_selector_text_;
    std::string image_boot_selector_text_;
    ftxui::Component base_system_selector_;
    ftxui::Component book_focus_selector_;
    ftxui::Component init_system_selector_;
    ftxui::Component mta_selector_;
    ftxui::Component optimization_preset_selector_;
    ftxui::Component test_level_selector_;
    ftxui::Component build_tree_selector_;
    ftxui::Component package_format_selector_;
    ftxui::Component track_method_selector_;
    ftxui::Component locale_set_selector_;
    ftxui::Component network_mode_selector_;
    ftxui::Component image_format_selector_;
    ftxui::Component image_boot_selector_;

    // Value rows (each opens a choice or text dialog) and checkboxes.
    ftxui::Component name_row_;
    ftxui::Component architecture_row_;
    ftxui::Component target_cpu_row_;
    ftxui::Component cpu_preset_paths_row_;
    ftxui::Component custom_file_row_;
    ftxui::Component blfs_overlay_row_;
    std::array<ftxui::Component, 5> book_revision_rows_;

    // Target CPU picker state (ConfigMenuCpuPicker.cpp).
    /// @brief The open picker; empty while it is closed.
    std::optional<CpuPresetPicker> cpu_picker_;
    bool show_cpu_picker_ = false;
    /// @brief Whether the details fill the dialog (`Tab` when they stand below the list).
    bool cpu_picker_details_only_ = false;
    /// @brief Search text the filter field edits.
    std::string cpu_picker_filter_;
    ftxui::Component cpu_picker_filter_input_;
    /// @brief Row that gets the focus back when the picker closes.
    ftxui::Component cpu_picker_trigger_;
    /// @brief Instruction-set flags of this host's processor, read when the picker first opens.
    std::optional<std::set<std::string>> host_cpu_flags_;

    // Book revision picker state.
    /// @brief Book (LFS, MLFS, BLFS, GLFS, SLFS order) whose picker is open.
    std::size_t revision_book_ = 0;
    ftxui::Component revision_trigger_;
    RevisionCatalog revision_catalog_;
    /// @brief Policy of the open book; picks the listed branches and tags.
    std::unique_ptr<const parser::BookPolicy> revision_policy_;
    std::vector<RevisionTypeEntry> revision_types_;
    /// @brief Whether the shared choice dialog shows the revision type list.
    bool revision_types_open_ = false;
    RevisionList revision_list_;
    bool show_revision_list_ = false;
    int selected_revision_row_ = 0;
    ftxui::Component revision_filter_input_;
    /// @brief Fetch progress or the last error, shown in the revision dialogs.
    std::string revision_message_;
    bool revision_fetching_ = false;
    /// @brief Cached row status and the pin it was computed for.
    std::array<std::string, 5> revision_status_{};
    std::array<std::string, 5> revision_status_pin_{};
    std::array<bool, 5> revision_status_ready_{};
    ftxui::Component jobs_row_;
    ftxui::Component toggle_adaptive_jobs_;
    ftxui::Component memory_reserve_row_;
    ftxui::Component cache_dir_row_;
    ftxui::Component source_cache_dir_row_;
    ftxui::Component download_retries_row_;
    ftxui::Component download_timeout_row_;
    ftxui::Component keep_build_trees_row_;
    ftxui::Component build_tree_dir_row_;
    ftxui::Component hostname_row_;
    ftxui::Component timezone_row_;
    ftxui::Component locale_row_;
    ftxui::Component keymap_row_;
    ftxui::Component console_font_row_;
    ftxui::Component console_loglevel_row_;
    ftxui::Component fstab_file_row_;
    ftxui::Component paper_size_row_;
    ftxui::Component network_device_row_;
    ftxui::Component ip_address_row_;
    ftxui::Component gateway_row_;
    ftxui::Component dns_server_row_;
    ftxui::Component secondary_dns_server_row_;
    ftxui::Component domain_name_row_;
    ftxui::Component kernel_config_row_;
    ftxui::Component kernel_version_row_;
    ftxui::Component kernel_headers_row_;
    ftxui::Component firmware_revision_row_;
    ftxui::Component intel_microcode_row_;
    ftxui::Component root_device_row_;
    ftxui::Component root_fstype_row_;
    ftxui::Component toggle_rec_;
    ftxui::Component toggle_opt_;
    ftxui::Component toggle_del_la_files_;
    ftxui::Component toggle_strip_binaries_;
    ftxui::Component toggle_save_temp_system_;
    ftxui::Component toggle_track_files_;
    ftxui::Component package_dir_row_;
    ftxui::Component temp_system_output_row_;
    ftxui::Component optimization_cflags_row_;
    ftxui::Component optimization_cxxflags_row_;
    ftxui::Component optimization_ldflags_row_;
    ftxui::Component optimization_rustflags_row_;
    ftxui::Component image_output_row_;
    ftxui::Component image_size_row_;
    ftxui::Component image_esp_size_row_;
    ftxui::Component image_cmdline_row_;
    ftxui::Component image_initramfs_checkbox_;

    // Kernel options of the wanted packages (Kernel Options page).
    /// @brief `[system].kernel_package_options` checkbox on the Kernel & Storage page.
    ftxui::Component kernel_package_options_checkbox_;
    /// @brief The same checkbox on the Kernel Options page.
    ftxui::Component kernel_options_page_checkbox_;
    /// @brief Requirements listed when the page was last opened.
    std::vector<core::KernelRequirement> kernel_requirements_;
    /// @brief One row per requirement; the list menu points into it.
    std::vector<std::string> kernel_option_rows_;
    /// @brief Focused row of the list.
    int kernel_option_index_ = 0;
    /// @brief Scrollable list of kernel_option_rows_.
    ftxui::Component kernel_option_menu_;

    // Book placeholders of the wanted packages (Book Placeholders page).
    /// @brief Placeholders listed when the page was last opened, sorted by key.
    std::vector<PlaceholderSetting> placeholder_settings_;
    /// @brief Edited value of every key listed so far; the rows point into it.
    std::map<std::string, std::string> placeholder_values_;
    /// @brief Book whose default applies to each key listed so far.
    std::map<std::string, core::BookSource> placeholder_books_;
    /// @brief Keys whose value the user stored in a dialog.
    std::set<std::string> placeholder_edited_;
    /// @brief One value row per listed placeholder.
    ftxui::Components placeholder_rows_;
    /// @brief Container holding placeholder_rows_; rebuilt when the page opens.
    ftxui::Component placeholder_rows_container_;

    // Users & Passwords page (ConfigMenuUsers.cpp).
    /// @brief Edited `[system].root_password_hash`.
    std::string root_password_hash_ = config_.accounts.root_password_hash;
    /// @brief Edited `[[users]]` entries; the rows point into them.
    std::vector<std::unique_ptr<UserEdit>> user_edits_;
    /// @brief Entries and rows of the previous rebuild, kept alive until the next one
    ///        because a Remove button rebuilds the page from inside its own handler.
    std::vector<std::unique_ptr<UserEdit>> retired_user_edits_;
    ftxui::Components retired_user_rows_;
    ftxui::Component root_password_row_;
    /// @brief Rows of each user: name, groups, shell, password, sudo, expiry, Remove.
    std::vector<ftxui::Components> user_row_groups_;
    ftxui::Component user_rows_container_;
    ftxui::Component add_user_button_;

    // Text dialog of value rows (ConfigMenuEdit.cpp).
    bool show_text_modal_ = false;
    std::string text_modal_buffer_;
    int text_modal_cursor_ = 0;
    std::string text_modal_error_;
    std::shared_ptr<ValueSetting> text_modal_setting_;
    ftxui::Component text_modal_trigger_;
    ftxui::Component text_modal_input_;
    /// @brief Masked field used instead of text_modal_input_ for password rows.
    ftxui::Component text_modal_secret_input_;
    /// @brief Whether a password dialog asks for the second, confirming entry.
    bool text_modal_repeat_ = false;
    /// @brief First password entry, wiped when the dialog closes.
    std::string text_modal_first_secret_;
    /// @brief Typed text the cached preview line belongs to.
    std::string text_modal_preview_input_;
    std::string text_modal_preview_;
    bool text_modal_preview_ready_ = false;

    // Package browser.
    PackageBrowserState browser_{available_packages_, config_.selected_packages,
                                 config_.include_recommended, config_.include_optional,
                                 config_.mta};
    int active_book_ = 0;
    ftxui::Component search_box_;
    /// @brief Last rendered size of each book's list pane; used to size the
    ///        scroll window exactly instead of guessing the surrounding chrome.
    std::array<ftxui::Box, kBookTabCount> list_pane_boxes_{};
    ftxui::Component package_tabs_;

    // Navigation and pages.
    int active_main_page_ = 0;
    int active_settings_page_ = 0;
    int last_settings_category_ = 0;
    int focused_book_ = active_book_;
    std::vector<std::string> top_navigation_labels_;
    ftxui::Component book_navigation_;
    ftxui::Component settings_main_menu_;
    ftxui::Components settings_category_buttons_;
    std::array<std::vector<std::string>, detail::kSettingsPageCount> settings_back_labels_;
    std::array<int, detail::kSettingsPageCount> settings_back_indexes_ = {};
    ftxui::Components settings_back_menus_;
    ftxui::Component settings_pages_;
    ftxui::Component main_pages_;
    std::string save_button_label_ = "Save & Exit [F10]";
    std::string quit_button_label_ = "Cancel [Esc]";
    ftxui::Component btn_save_;
    ftxui::Component btn_quit_;
    ftxui::Component layout_;

    // Commands tab (CommandsPage.cpp); declared last so a running command
    // stops before the screen it redraws is destroyed.
    std::string config_path_;
    std::shared_ptr<CommandsPage> commands_page_;
};
} // namespace alfs::tui
