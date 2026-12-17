#include "alfs/tui/ConfigMenu.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Runs the interactive package and distribution configuration interface.
///
/// @param config Configuration edited by the user.
/// @param available_packages Parsed packages available for selection.
/// @param placeholder_rules Aliases and defaults of book placeholders.
/// @param load_base_book Re-parses the base book when the base system changes.
/// @param config_path Path of the loaded `distro.toml`, for the Commands tab.
/// @param load_all_books Re-parses every configured book after `fetch`.
/// @return True when the user confirms the configuration.
/// @throws None.
bool ConfigMenu::run(core::DistroConfig &config,
                     const std::vector<core::PackageNode> &available_packages,
                     const core::PlaceholderRules &placeholder_rules,
                     const BaseBookLoader &load_base_book, const std::string &config_path,
                     const BaseBookLoader &load_all_books)
{
    Session session(config, available_packages, placeholder_rules, load_base_book, config_path);
    session.set_all_books_loader(load_all_books);
    return session.run();
}

/// @brief Builds every component for the given configuration.
///
/// @param config Configuration edited by the user.
/// @param available_packages Parsed packages available for selection.
/// @param placeholder_rules Aliases and defaults of book placeholders.
/// @param load_base_book Re-parses the base book when the base system changes.
/// @param config_path Path of the loaded `distro.toml`, for the Commands tab.
/// @throws None.
ConfigMenu::Session::Session(core::DistroConfig &config,
                             const std::vector<core::PackageNode> &available_packages,
                             const core::PlaceholderRules &placeholder_rules,
                             BaseBookLoader load_base_book, std::string config_path)
    : config_(config)
    , available_packages_(available_packages)
    , placeholder_rules_(placeholder_rules)
    , load_base_book_(std::move(load_base_book))
    , config_path_(std::move(config_path))
{
    if (browser_.book_source(0) != selected_base_book())
        browser_.reload_packages(selected_base_book());
    build_selection_modal();
    build_text_modal();
    build_profile_controls();
    build_search_box();
    Components package_pages = build_package_pages();
    build_navigation();
    package_tabs_ = Container::Tab(std::move(package_pages), &active_book_);
    build_settings_menu();
    build_system_controls();
    build_book_revision_controls();
    build_console_controls();
    build_network_controls();
    build_kernel_controls();
    build_build_controls();
    build_source_controls();
    build_output_controls();
    build_optimization_controls();
    build_settings_back_menus();
    build_image_controls();
    build_placeholder_controls();
    build_user_controls();
    build_settings_pages();
    build_layout();
    if (commands_page_->offers_attach())
    {
        switch_to_tab(kCommandsTab); // a build is running or was interrupted
    }
}

/// @brief Runs the interactive loop.
///
/// @return True when the user saved the configuration.
/// @throws None.
bool ConfigMenu::Session::run()
{
    /// @brief Renders the full-height package browser, settings pages, and modal overlays.
    auto renderer = Renderer(layout_, [this] { return render(); });
    /// @brief Handles global configurator shortcuts before forwarding other events.
    auto interactive = CatchEvent(renderer, [this](Event event) { return handle_event(event); });
    screen_.Loop(interactive);
    return saved_;
}

/// @brief Creates the choice dialog shared by every selector row.
///
/// @throws None.
void ConfigMenu::Session::build_selection_modal()
{
    MenuOption selection_modal_menu_option = MenuOption::Vertical();
    selection_modal_menu_option.focused_entry = &selected_selection_modal_entry_;
    selection_modal_menu_option.entries_option.transform = mc_menu_entry;
    /// @brief Applies the active modal choice when the menu receives Enter.
    selection_modal_menu_option.on_enter = [this]
    {
        apply_selection_modal_choice();
    };
    auto selection_modal_menu = Menu(&selection_modal_entries_, &selected_selection_modal_entry_,
                                     selection_modal_menu_option);
    /// @brief Applies a modal choice with Space while preserving normal Menu events.
    selection_modal_events_ = CatchEvent(selection_modal_menu,
                                         [this](Event event)
                                         {
                                             if (event != Event::Character(' '))
                                             {
                                                 return false;
                                             }
                                             apply_selection_modal_choice();
                                             return true;
                                         });
}

/// @brief Applies the highlighted choice of the open dialog.
///
/// @throws None.
void ConfigMenu::Session::apply_selection_modal_choice()
{
    // Copied first: applying a choice clears the stored callback.
    const std::function<void(int)> apply = selection_modal_apply_;
    if (apply)
    {
        apply(selected_selection_modal_entry_);
    }
}

/// @brief Restores focus to the setting row after a selection dialog closes.
///
/// @throws None.
void ConfigMenu::Session::close_selection_modal()
{
    show_selection_modal_ = false;
    revision_types_open_ = false;
    firmware_picker_open_ = false;
    selection_modal_apply_ = {};
    const Component trigger = selection_modal_trigger_;
    selection_modal_trigger_ = nullptr;
    if (trigger)
    {
        trigger->TakeFocus();
    }
}

/// @brief Creates a focusable setting row that opens a described choice dialog.
///
/// @param title Banner text shown in the modal dialog.
/// @param label Setting name rendered in the page.
/// @param values Canonical setting values corresponding to the choices.
/// @param display_values Human-readable values for the selector and menu.
/// @param descriptions Short explanations paired with each menu choice.
/// @param selected Current choice index, updated only after confirmation.
/// @param row_text Mutable displayed label for the selector button.
/// @param on_selected Side effects to run after a choice is confirmed.
/// @param selector Component receiving focus when the modal is closed.
/// @param enabled Predicate that disables opening when the row is locked.
/// @throws None.
void ConfigMenu::Session::make_choice_selector(std::string title, std::string label,
                                               std::vector<std::string> values,
                                               std::vector<std::string> display_values,
                                               std::vector<std::string> descriptions, int &selected,
                                               std::string &row_text,
                                               std::function<void(int)> on_selected,
                                               Component &selector, std::function<bool()> enabled)
{
    row_text = format_selector_row(label, display_values[static_cast<std::size_t>(selected)]);
    int *selected_index = &selected;
    std::string *display_text = &row_text;
    Component *selector_component = &selector;
    selector = Button(
        &row_text,
        [this, title = std::move(title), label = std::move(label), values = std::move(values),
         display_values = std::move(display_values), descriptions = std::move(descriptions),
         on_selected = std::move(on_selected), enabled = std::move(enabled), selected_index,
         display_text, selector_component]
        {
            if (enabled && !enabled())
            {
                return;
            }
            selection_modal_title_ = title;
            selection_modal_entries_.clear();
            for (std::size_t index = 0; index < display_values.size(); ++index)
            {
                selection_modal_entries_.push_back(display_values[index] + "  —  " +
                                                   descriptions[index]);
            }
            selected_selection_modal_entry_ = *selected_index;
            selection_modal_trigger_ = *selector_component;
            /// @brief Applies the chosen value and returns focus to its selector row.
            selection_modal_apply_ = [this, label, values, display_values, on_selected,
                                      selected_index, display_text](int choice_index)
            {
                if (choice_index < 0 || choice_index >= static_cast<int>(values.size()))
                {
                    return;
                }
                *selected_index = choice_index;
                if (on_selected)
                {
                    on_selected(choice_index);
                }
                *display_text = format_selector_row(
                    label, display_values[static_cast<std::size_t>(choice_index)]);
                close_selection_modal();
            };
            show_selection_modal_ = true;
            selection_modal_events_->TakeFocus();
        },
        mc_selector_option());
}

/// @brief Creates the profile selectors, identity and cache inputs, and the MTA selector.
///
/// @throws None.
void ConfigMenu::Session::build_profile_controls()
{
    /// @brief Locks the base-system choice whenever GLFS focus is selected.
    const std::function<bool()> base_system_choice_enabled = [this]
    {
        return selected_book_focus_ != 2;
    };
    make_choice_selector(
        "SELECT BASE SYSTEM", "Base system", base_system_values_, base_system_labels_,
        base_system_descriptions_, selected_base_system_, base_system_selector_text_,
        [this](int /*selected*/) { reload_base_book(); }, base_system_selector_,
        base_system_choice_enabled);
    /// @brief Forces the MLFS base whenever the user chooses the GLFS focus.
    make_choice_selector(
        "SELECT BOOK FOCUS", "Book focus", book_focus_values_, book_focus_labels_,
        book_focus_descriptions_, selected_book_focus_, book_focus_selector_text_,
        [this](int selected)
        {
            if (selected == 2)
            {
                selected_base_system_ = 1;
                base_system_selector_text_ =
                    format_selector_row("Base system", base_system_labels_[1]);
                reload_base_book();
            }
        },
        book_focus_selector_);
    make_choice_selector("SELECT INIT SYSTEM", "Init system", init_systems_, init_systems_,
                         init_system_descriptions_, selected_init_system_,
                         init_system_selector_text_, {}, init_system_selector_);
    architecture_row_ =
        make_value_setting({.label = "Target architecture",
                            .title = "SELECT TARGET ARCHITECTURE",
                            .value = &target_arch_,
                            .choices = {{"x86_64", "64-bit PC"}, {"i686", "32-bit PC (LFS only)"}},
                            .hint = "Machine name used in the target triplet."});
    custom_file_row_ = make_value_setting(
        {.label = "Custom packages TOML",
         .title = "CUSTOM PACKAGES FILE",
         .value = &custom_file_,
         .empty_text = "none",
         .hint = "Host path of a custom_packages.toml with extra package recipes."});
    blfs_overlay_row_ = make_value_setting(
        {.label = "BLFS overlay directories",
         .title = "BLFS OVERLAY DIRECTORIES",
         .value = &blfs_overlay_text_,
         .empty_text = "none",
         .hint = "Comma-separated directories of BLFS-format pages laid out like blfs-xml."});
    /// @brief Refreshes dependency closure after a different MTA is selected.
    make_choice_selector(
        "SELECT MTA PROVIDER", "MTA (server-mail provider)", mta_values_, mta_labels_,
        mta_descriptions_, selected_mta_, mta_selector_text_, [this](int selected)
        { browser_.set_mta(mta_values_[static_cast<std::size_t>(selected)]); }, mta_selector_);
}

/// @brief Creates the single-line package search field.
///
/// @throws None.
void ConfigMenu::Session::build_search_box()
{
    InputOption search_opt;
    search_opt.transform = mc_input_option().transform;
    // The search filter is a single-line field; never let Return insert a newline.
    search_opt.multiline = false;
    search_opt.on_change = [this]
    {
        browser_.set_search_query(browser_.search_query);
    };
    search_box_ = Input(&browser_.search_query, "Type to filter packages...", search_opt);
}

/// @brief Creates the top navigation bar (book tabs and the Settings tab).
///
/// @throws None.
void ConfigMenu::Session::build_navigation()
{
    MenuOption book_tab_option = MenuOption::Horizontal();
    book_tab_option.focused_entry = &focused_book_;
    book_tab_option.entries_option.transform = [this](const EntryState &state)
    {
        EntryState tab_state = state;
        if (state.index == kCommandsTab)
        {
            tab_state.active = active_main_page_ == kCommandsMainPage;
        }
        else
        {
            tab_state.active = state.index == kSettingsTab
                                   ? active_main_page_ == 1
                                   : state.index == active_book_ && active_main_page_ == 0;
        }
        return mc_book_tab(tab_state);
    };
    book_tab_option.on_change = [this]
    {
        activate_top_tab();
    };
    book_tab_option.on_enter = [this]
    {
        activate_top_tab();
        if (focused_book_ == kSettingsTab && settings_main_menu_)
        {
            focus_settings_main_menu();
        }
        else if (focused_book_ < kSettingsTab && package_tabs_)
        {
            package_tabs_->TakeFocus();
        }
    };
    top_navigation_labels_ = browser_.book_tab_labels;
    top_navigation_labels_.push_back(std::to_string(kSettingsTab + 1) + ":SETTINGS");
    top_navigation_labels_.push_back(std::to_string(kCommandsTab + 1) + ":COMMANDS");
    book_navigation_ = Menu(&top_navigation_labels_, &focused_book_, book_tab_option);
}

/// @brief Updates the visible page as a top navigation tab changes.
///
/// @throws None.
void ConfigMenu::Session::activate_top_tab()
{
    if (focused_book_ == kCommandsTab)
    {
        active_main_page_ = kCommandsMainPage;
    }
    else if (focused_book_ == kSettingsTab)
    {
        last_settings_category_ = 0;
        active_main_page_ = 1;
        active_settings_page_ = 0;
    }
    else
    {
        active_book_ = focused_book_;
        active_main_page_ = 0;
    }
}

/// @brief Creates the Settings Main Menu category buttons.
///
/// @throws None.
void ConfigMenu::Session::build_settings_menu()
{
    const std::vector<std::string> settings_category_labels = {"  Profile & Books  --->",
                                                               "  Dependencies  --->",
                                                               "  System Identity & Locale  --->",
                                                               "  Console  --->",
                                                               "  Network  --->",
                                                               "  Kernel & Storage  --->",
                                                               "  Build & Optimization  --->",
                                                               "  Sources & Downloads  --->",
                                                               "  Outputs & Packaging  --->",
                                                               "  Disk Image  --->",
                                                               "  Book Placeholders  --->",
                                                               "  Users & Passwords  --->"};
    for (std::size_t category = 0; category < settings_category_labels.size(); ++category)
    {
        // A category button selects and focuses its one-based settings page.
        const int page = static_cast<int>(category + 1);
        ButtonOption option = mc_selector_option();
        option.on_click = [this, page]
        {
            if (page == kPlaceholderSettingsPage)
            {
                refresh_placeholder_settings();
            }
            last_settings_category_ = page - 1;
            active_settings_page_ = page;
            active_main_page_ = 1;
            if (settings_pages_)
            {
                settings_pages_->TakeFocus();
            }
        };
        settings_category_buttons_.push_back(
            Button(settings_category_labels[category], option.on_click, option));
    }
    settings_main_menu_ = Container::Vertical(settings_category_buttons_);
}

/// @brief Focuses the last opened category entry instead of a static heading.
///
/// @throws None.
void ConfigMenu::Session::focus_settings_main_menu()
{
    if (!settings_category_buttons_.empty())
    {
        const int maximum_index = static_cast<int>(settings_category_buttons_.size()) - 1;
        const int category_index = std::clamp(last_settings_category_, 0, maximum_index);
        settings_category_buttons_[static_cast<std::size_t>(category_index)]->TakeFocus();
    }
    else if (settings_main_menu_)
    {
        settings_main_menu_->TakeFocus();
    }
}

/// @brief Creates the "Back to settings menu" entry of every settings page.
///
/// @throws None.
void ConfigMenu::Session::build_settings_back_menus()
{
    for (auto &labels : settings_back_labels_)
    {
        labels.push_back("  [..] Back to settings menu");
    }
    for (std::size_t page_index = 0; page_index < settings_back_labels_.size(); ++page_index)
    {
        MenuOption back_opt;
        back_opt.focused_entry = &settings_back_indexes_[page_index];
        back_opt.entries_option.transform = mc_menu_entry;
        back_opt.on_enter = [this]
        {
            active_main_page_ = 1;
            active_settings_page_ = 0;
            focus_settings_main_menu();
        };
        settings_back_menus_.push_back(Menu(&settings_back_labels_[page_index],
                                            &settings_back_indexes_[page_index], back_opt));
    }
}

/// @brief Creates the settings page tab container.
///
/// @throws None.
void ConfigMenu::Session::build_settings_pages()
{
    // Every page is created before the container, in tab order.
    Components pages = {make_settings_main_page(), make_profile_page(), make_dependencies_page(),
                        make_identity_page(),      make_console_page(), make_network_page(),
                        make_kernel_page(),        make_build_page(),   make_sources_page(),
                        make_outputs_page(),       make_image_page(),   make_placeholders_page(),
                        make_users_page()};
    settings_pages_ = Container::Tab(std::move(pages), &active_settings_page_);
}

/// @brief Assembles the package browser, the pages, the dialogs, and the action buttons.
///
/// @throws None.
void ConfigMenu::Session::build_layout()
{
    auto package_browser_content = Container::Vertical({package_tabs_});
    auto package_browser =
        Renderer(package_browser_content, [this] { return render_package_browser(); });
    main_pages_ = Container::Tab({package_browser, settings_pages_, build_commands_page()},
                                 &active_main_page_);

    btn_save_ = Button(&save_button_label_, [this] { save_and_exit(); }, mc_action_button_option());
    btn_quit_ =
        Button(&quit_button_label_, [this] { cancel_and_exit(); }, mc_action_button_option());
    layout_ =
        Container::Vertical({book_navigation_, main_pages_, Maybe(search_box_, &show_search_modal_),
                             Maybe(selection_modal_events_, &show_selection_modal_),
                             Maybe(text_modal_input_, &show_text_modal_),
                             Maybe(revision_filter_input_, &show_revision_list_),
                             Container::Horizontal({btn_save_, btn_quit_})});
}

/// @brief Creates the Commands tab; it redraws the screen when a running command prints.
///
/// @return Renderer of the Commands page; its keys arrive through `handle_event`.
/// @throws None.
Component ConfigMenu::Session::build_commands_page()
{
    CommandsHost host{
        .request_redraw = [this] { screen_.PostEvent(Event::Custom); },
        .apply_edits = [this] { return apply_edits_for_command(); },
        .save_config = [this] { return save_config_for_command(); },
        .books_fetched = [this] { books_fetched(); },
        .with_terminal = [this](const std::function<void()> &work)
        { screen_.WithRestoredIO(work)(); },
        .save_defaults = [this](const std::vector<std::pair<std::string, std::string>> &settings)
        { return save_command_defaults(settings); }};
    commands_page_ =
        std::make_shared<CommandsPage>(config_, config_path_, std::string{}, std::move(host));
    return Renderer(
        [this]
        {
            // The frame, top bar, action row, separator, and key hints take six rows.
            return commands_page_->render(Terminal::Size().dimy - 6);
        });
}
} // namespace alfs::tui
