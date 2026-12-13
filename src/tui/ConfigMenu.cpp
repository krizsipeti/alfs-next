#include "alfs/tui/ConfigMenu.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Runs the interactive package and distribution configuration interface.
///
/// @param config Configuration edited by the user.
/// @param available_packages Parsed packages available for selection.
/// @return True when the user confirms the configuration.
/// @throws None.
bool ConfigMenu::run(core::DistroConfig &config,
                     const std::vector<core::PackageNode> &available_packages)
{
    Session session(config, available_packages);
    return session.run();
}

/// @brief Builds every component for the given configuration.
///
/// @param config Configuration edited by the user.
/// @param available_packages Parsed packages available for selection.
/// @throws None.
ConfigMenu::Session::Session(core::DistroConfig &config,
                             const std::vector<core::PackageNode> &available_packages)
    : config_(config)
    , available_packages_(available_packages)
{
    build_selection_modal();
    build_profile_controls();
    build_search_box();
    Components package_pages = build_package_pages();
    build_navigation();
    package_tabs_ = Container::Tab(std::move(package_pages), &active_book_);
    build_settings_menu();
    build_system_controls();
    build_build_controls();
    build_optimization_controls();
    build_settings_back_menus();
    build_image_controls();
    build_settings_pages();
    build_layout();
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
    make_choice_selector("SELECT BASE SYSTEM", "Base system", base_system_values_,
                         base_system_labels_, base_system_descriptions_, selected_base_system_,
                         base_system_selector_text_, {}, base_system_selector_,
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
            }
        },
        book_focus_selector_);
    make_choice_selector("SELECT INIT SYSTEM", "Init system", init_systems_, init_systems_,
                         init_system_descriptions_, selected_init_system_,
                         init_system_selector_text_, {}, init_system_selector_);
    name_input_ = Input(&distro_name_, "Distribution name", mc_input_option());
    architecture_input_ = Input(&target_arch_, "Target architecture", mc_input_option());
    custom_file_input_ = Input(&custom_file_, "Optional custom_packages.toml", mc_input_option());
    jobs_input_ = Input(&jobs_text_, "Jobs", mc_input_option());
    cache_dir_input_ = Input(&cache_dir_, "Optional source cache directory", mc_input_option());
    source_cache_dir_input_ =
        Input(&source_cache_dir_, "Optional local source cache dir", mc_input_option());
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
        tab_state.active = state.index == 6 ? active_main_page_ == 1
                                            : state.index == active_book_ && active_main_page_ == 0;
        return mc_book_tab(tab_state);
    };
    book_tab_option.on_change = [this]
    {
        activate_top_tab();
    };
    book_tab_option.on_enter = [this]
    {
        activate_top_tab();
        if (focused_book_ == 6 && settings_main_menu_)
        {
            focus_settings_main_menu();
        }
        else if (focused_book_ != 6 && package_tabs_)
        {
            package_tabs_->TakeFocus();
        }
    };
    top_navigation_labels_ = browser_.book_tab_labels;
    top_navigation_labels_.push_back("7:SETTINGS");
    book_navigation_ = Menu(&top_navigation_labels_, &focused_book_, book_tab_option);
}

/// @brief Updates the visible page as a top navigation tab changes.
///
/// @throws None.
void ConfigMenu::Session::activate_top_tab()
{
    if (focused_book_ == 6)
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
    const std::vector<std::string> settings_category_labels = {"  Book & Distribution  --->",
                                                               "  Dependencies  --->",
                                                               "  Build Settings  --->",
                                                               "  Build Layout & Sources  --->",
                                                               "  Optimization  --->",
                                                               "  System & Locale (Ch. 8-9)  --->",
                                                               "  Kernel & Storage (Ch. 10)  --->",
                                                               "  Disk Image  --->"};
    for (std::size_t category = 0; category < settings_category_labels.size(); ++category)
    {
        // A category button selects and focuses its one-based settings page.
        const int page = static_cast<int>(category + 1);
        ButtonOption option = mc_selector_option();
        option.on_click = [this, page]
        {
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
    Component settings_main_page = make_settings_main_page();
    Component distribution_page = make_distribution_page();
    Component dependencies_page = make_dependencies_page();
    Component build_settings_page = make_build_settings_page();
    Component build_layout_page = make_build_layout_page();
    Component optimization_page = make_optimization_page();
    Component system_page = make_system_page();
    Component kernel_page = make_kernel_page();
    Component image_page = make_image_page();
    settings_pages_ = Container::Tab({settings_main_page, distribution_page, dependencies_page,
                                      build_settings_page, build_layout_page, optimization_page,
                                      system_page, kernel_page, image_page},
                                     &active_settings_page_);
}

/// @brief Assembles the package browser, the pages, the dialogs, and the action buttons.
///
/// @throws None.
void ConfigMenu::Session::build_layout()
{
    auto package_browser_content = Container::Vertical({package_tabs_});
    auto package_browser =
        Renderer(package_browser_content, [this] { return render_package_browser(); });
    main_pages_ = Container::Tab({package_browser, settings_pages_}, &active_main_page_);

    text_inputs_ = {name_input_,
                    architecture_input_,
                    custom_file_input_,
                    jobs_input_,
                    cache_dir_input_,
                    source_cache_dir_input_,
                    download_retries_input_,
                    download_timeout_input_,
                    keep_build_trees_input_,
                    package_dir_input_,
                    optimization_cflags_input_,
                    optimization_cxxflags_input_,
                    optimization_ldflags_input_,
                    optimization_rustflags_input_,
                    temp_system_output_input_,
                    hostname_input_,
                    timezone_input_,
                    locale_input_,
                    keymap_input_,
                    console_font_input_,
                    console_loglevel_input_,
                    fstab_file_input_,
                    secondary_dns_server_input_,
                    paper_size_input_,
                    kernel_config_input_,
                    root_device_input_,
                    root_fstype_input_,
                    network_device_input_,
                    ip_address_input_,
                    gateway_input_,
                    dns_server_input_,
                    domain_name_input_,
                    image_output_input_,
                    image_size_input_,
                    image_esp_size_input_,
                    image_cmdline_input_};

    btn_save_ = Button(&save_button_label_, [this] { save_and_exit(); }, mc_action_button_option());
    btn_quit_ =
        Button(&quit_button_label_, [this] { cancel_and_exit(); }, mc_action_button_option());
    layout_ =
        Container::Vertical({book_navigation_, main_pages_, Maybe(search_box_, &show_search_modal_),
                             Maybe(selection_modal_events_, &show_selection_modal_),
                             Container::Horizontal({btn_save_, btn_quit_})});
}
} // namespace alfs::tui
