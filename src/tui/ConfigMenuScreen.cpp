#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Renders the full-height package browser, settings pages, and modal overlays.
///
/// @return Complete configurator screen.
/// @throws None.
Element ConfigMenu::Session::render()
{
    for (std::size_t book_index = 0; book_index < browser_.book_tab_labels.size(); ++book_index)
    {
        top_navigation_labels_[book_index] = browser_.book_tab_labels[book_index];
    }
    const auto screen_size = Terminal::Size();
    const bool narrow = screen_size.dimx < 80;
    save_button_label_ = narrow ? "Save&Exit [F10]" : "Save & Exit [F10]";
    quit_button_label_ = narrow ? "Quit [Esc]" : "Cancel [Esc]";
    if (screen_size.dimx < 60 || screen_size.dimy < 16)
    {
        return render_too_small(screen_size);
    }
    Element base_ui = render_base_ui(screen_size);
    if (show_quit_confirm_)
    {
        return render_quit_dialog(std::move(base_ui));
    }
    if (show_search_modal_)
    {
        return render_search_dialog(std::move(base_ui));
    }
    if (show_selection_modal_)
    {
        return render_selection_dialog(std::move(base_ui));
    }
    if (show_text_modal_)
    {
        return render_text_dialog(std::move(base_ui));
    }
    if (show_revision_list_)
    {
        return render_revision_list(std::move(base_ui));
    }
    if (show_cpu_picker_)
    {
        return render_cpu_picker(std::move(base_ui));
    }
    if (!show_symbol_info_)
    {
        return base_ui;
    }
    return render_details_view(std::move(base_ui));
}

/// @brief Renders the notice shown instead of the UI in a too small terminal.
///
/// @param screen_size Current terminal size.
/// @return Centered notice.
/// @throws None.
Element ConfigMenu::Session::render_too_small(const Dimensions &screen_size) const
{
    return vbox({filler(), text("Terminal too small") | bold | color(Color::Yellow) | hcenter,
                 text(std::to_string(screen_size.dimx) + "x" + std::to_string(screen_size.dimy) +
                      " (needs at least 60x16)") |
                     hcenter,
                 text(show_quit_confirm_
                          ? "Quit without saving? Y discard, S save, N keep editing"
                          : "Enlarge the window; Ctrl+S saves, F10 saves and exits.") |
                     dim | hcenter,
                 filler()}) |
           flex | color(Color::White) | kMcPanelBackground;
}

/// @brief Renders the top bar, error banner, current page, action row, and key hints.
///
/// @param screen_size Current terminal size.
/// @return Configurator screen without dialogs.
/// @throws None.
Element ConfigMenu::Session::render_base_ui(const Dimensions &screen_size)
{
    const bool compact = screen_size.dimx < 100;
    const Element header =
        hbox({compact ? emptyElement()
                      : text(" ALFS-NEXT ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
              compact ? emptyElement() : text(" "), book_navigation_->Render() | flex}) |
        bgcolor(kMcCyan) | xflex;
    // The error banner takes a row only while there is an error, and the
    // page frame directly below the cyan top bar needs no extra
    // separator, so the package list gets the full height.
    Element error_banner = config_error_.empty()
                               ? emptyElement()
                               : hbox({text(" " + config_error_ + " "), filler()}) |
                                     bgcolor(Color::Red) | color(Color::White) | bold | xflex;
    if (config_error_.empty() && !notice_.empty())
    {
        error_banner = hbox({text(" " + notice_ + " "), filler()}) | bgcolor(Color::Green) |
                       color(Color::Black) | bold | xflex;
    }
    std::vector<std::pair<std::string, std::string>> hints =
        active_main_page_ == 0
            ? std::vector<std::pair<std::string, std::string>>{{"Space", "Toggle"},
                                                               {"Enter", "Open"},
                                                               {"/", "Search"},
                                                               {"?", "Details"},
                                                               {"i", "Inspector"},
                                                               {"J/K", "Scroll inspector"},
                                                               {"s", "Selected only"},
                                                               {"a/n", "All/None"},
                                                               {"g", "Go to folder"},
                                                               {"1-5", "Books"},
                                                               {"6", "Settings"},
                                                               {"7", "Commands"},
                                                               {"Ctrl+S", "Save"},
                                                               {"F10", "Save & Exit"},
                                                               {"Esc", "Back/Quit"}}
            : std::vector<std::pair<std::string, std::string>>{
                  {"Up/Down", "Move"},   {"Enter", "Select/Edit"}, {"Space", "Toggle"},
                  {"Esc", "Back"},       {"1-5", "Books"},         {"Ctrl+S", "Save"},
                  {"F10", "Save & Exit"}};
    if (active_main_page_ == kCommandsMainPage)
    {
        hints = commands_page_->key_hints();
    }
    return vbox({header, error_banner, main_pages_->Render() | flex | kMcPanelBackground,
                 separator() | color(kMcBorder) | bgcolor(kMcBlue),
                 hbox({btn_save_->Render(), text("  "), btn_quit_->Render(), filler(),
                       text(status_summary(screen_size.dimx) + "  ")}) |
                     kMcPanelBackground | xflex,
                 render_key_hints(hints)}) |
           flex | color(Color::White) | kMcPanelBackground | kMcFrame;
}

/// @brief Overlays the "quit without saving?" confirmation.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_quit_dialog(Element base_ui)
{
    const Element quit_modal =
        vbox({hbox({text(" QUIT WITHOUT SAVING? ") | bgcolor(Color::Red) | color(Color::White) |
                        bold,
                    filler()}),
              separator() | color(kMcBorder) | bgcolor(kMcBlue),
              paragraph(" Changes to the package selection and settings "
                        "made in this session will be lost.") |
                  color(kMcLightCyan),
              text(""),
              hbox({text(" "), text(" Y ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                    text(" Discard  "), text(" S ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                    text(" Save & exit  "),
                    text(" N ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                    text(" Keep editing ")})}) |
        borderStyled(LIGHT, kMcBorder) | bgcolor(kMcBlue) | size(WIDTH, LESS_THAN, 64) | center;
    return dbox({std::move(base_ui), quit_modal | clear_under}) | flex;
}

/// @brief Overlays the package search dialog at the top-right corner.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_search_dialog(Element base_ui)
{
    const auto terminal_size = Terminal::Size();
    const std::size_t match_count =
        browser_.display_labels[static_cast<std::size_t>(active_book_)].size();
    const std::string match_label =
        std::to_string(match_count) + (match_count == 1 ? " match" : " matches");
    const Element search_modal =
        vbox(
            {hbox({text(" SEARCH PACKAGES ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                   filler()}),
             separator() | color(kMcBorder) | bgcolor(kMcBlue),
             hbox({text(" Filter: ") | color(Color::White), search_box_->Render() | flex}) |
                 kMcPanelBackground,
             text(" " + match_label + " in " + book_header(active_book_)) | color(Color::CyanLight),
             separator() | color(kMcBorder) | bgcolor(kMcBlue),
             text(" Enter Apply  |  Esc Clear & Close ") | color(Color::Yellow)}) |
        borderStyled(LIGHT, kMcBorder) | bgcolor(kMcBlue) |
        size(WIDTH, EQUAL, std::max(30, std::min(40, terminal_size.dimx - 8))) |
        size(HEIGHT, LESS_THAN, 8);
    // Dock the dialog at the top-right corner (over the inspector
    // header) so it never hides the result list on the left.
    const Element search_overlay = vbox(
        {text(""), text(""), hbox({filler(), search_modal | clear_under, text("  ")}), filler()});
    return dbox({std::move(base_ui), search_overlay}) | flex;
}

/// @brief Overlays the choice dialog of a selector row.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_selection_dialog(Element base_ui)
{
    const auto terminal_size = Terminal::Size();
    const Element selection_modal =
        vbox({hbox({text(" " + selection_modal_title_ + " ") | bgcolor(kMcCyan) |
                        color(Color::Black) | bold,
                    filler()}),
              separator() | color(kMcBorder) | bgcolor(kMcBlue),
              selection_modal_events_->Render() | vscroll_indicator | yframe | flex,
              separator() | color(kMcBorder) | bgcolor(kMcBlue),
              text(" Enter Select  |  Esc / q Cancel ") | color(Color::Yellow)}) |
        borderStyled(LIGHT, kMcBorder) | bgcolor(kMcBlue) |
        size(WIDTH, LESS_THAN, std::max(28, terminal_size.dimx - 6)) |
        size(HEIGHT, LESS_THAN, std::max(9, terminal_size.dimy - 4)) | center;
    return dbox({std::move(base_ui), selection_modal | clear_under}) | flex;
}

/// @brief Overlays the full-screen package details view.
///
/// @details The view always uses the whole screen (one column of margin);
/// its text is wrapped to the width, so it never needs horizontal scrolling.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the details view.
/// @throws None.
Element ConfigMenu::Session::render_details_view(Element base_ui)
{
    const auto terminal_size = Terminal::Size();
    const int modal_width = std::max(20, terminal_size.dimx - 2);
    const int modal_height = std::max(8, terminal_size.dimy - 2);
    std::vector<std::string> rows;
    for (const std::string &line : symbol_info_lines_)
    {
        for (std::string &row : wrap_text_rows(line, modal_width - 3))
        {
            rows.push_back(std::move(row));
        }
    }
    symbol_info_row_count_ = rows.size();
    // Border (2), title (1), two separators (2), footer (1).
    const std::size_t visible_line_count = static_cast<std::size_t>(std::max(1, modal_height - 6));
    const std::size_t maximum_scroll =
        rows.size() > visible_line_count ? rows.size() - visible_line_count : 0;
    symbol_info_scroll_ = std::min(symbol_info_scroll_, maximum_scroll);
    Elements visible_lines;
    const std::size_t visible_end = std::min(rows.size(), symbol_info_scroll_ + visible_line_count);
    for (std::size_t line_index = symbol_info_scroll_; line_index < visible_end; ++line_index)
    {
        Element row = text(rows[line_index]) | color(kMcLightCyan);
        if (line_index == 0)
        {
            row = row | color(Color::Yellow) | bold;
        }
        visible_lines.push_back(row);
    }
    const std::string scroll_hint =
        maximum_scroll == 0 ? "All " + std::to_string(rows.size()) + " lines"
                            : std::to_string(symbol_info_scroll_ + 1) + "-" +
                                  std::to_string(visible_end) + " / " + std::to_string(rows.size());
    const Element symbol_info_modal =
        vbox(
            {hbox({text(" PACKAGE DETAILS ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                   filler(), text(" Esc / q / ? Close ") | bgcolor(kMcCyan) | color(Color::Black)}),
             separator() | color(kMcBorder) | bgcolor(kMcBlue),
             vbox(std::move(visible_lines)) | flex,
             separator() | color(kMcBorder) | bgcolor(kMcBlue),
             hbox(
                 {text(" Up/Down j/k Line  PgUp/PgDn Space Page  Home/End ") | color(Color::Yellow),
                  filler(), text(" " + scroll_hint + " ") | color(Color::Yellow)})}) |
        borderStyled(LIGHT, kMcBorder) | bgcolor(kMcBlue) | size(WIDTH, EQUAL, modal_width) |
        size(HEIGHT, EQUAL, modal_height) | center;
    return dbox({std::move(base_ui), symbol_info_modal | clear_under}) | flex;
}

/// @brief Builds the status-bar summary, shortened to fit the terminal width.
///
/// @param width Current terminal width in columns.
/// @return Profile, selection counts, and SBU/disk totals in the longest
///         form that leaves room for the action buttons.
/// @throws None.
std::string ConfigMenu::Session::status_summary(int width) const
{
    const std::string profile =
        compose_profile(base_system_values_[static_cast<std::size_t>(selected_base_system_)],
                        book_focus_values_[static_cast<std::size_t>(selected_book_focus_)]);
    const std::string description = std::string(selected_base_system_ == 0 ? "LFS" : "MLFS") +
                                    " + " +
                                    (selected_book_focus_ == 0   ? "Base Only"
                                     : selected_book_focus_ == 1 ? "BLFS"
                                     : selected_book_focus_ == 2 ? "GLFS"
                                                                 : "SLFS");
    const std::string selected = std::to_string(browser_.selected_set.size());
    const std::string dependencies = std::to_string(std::count_if(
        browser_.implied_set.begin(), browser_.implied_set.end(), [](const std::string &node_id)
        { return !node_id.starts_with("lfs:") && !node_id.starts_with("mlfs:"); }));
    const std::string sbu = format_sbu_estimate(browser_.selected_estimated_sbu());
    const std::string disk = format_disk_estimate(browser_.selected_estimated_disk_mb());
    const std::vector<std::string> variants = {
        "Profile: " + profile + " (" + description + ") | " + selected + " selected + " +
            dependencies + " deps | ~" + sbu + " SBU, " + disk + " disk",
        profile + " | " + selected + " sel + " + dependencies + " deps | ~" + sbu + " SBU, " + disk,
        selected + "+" + dependencies + " pkgs | ~" + sbu + " SBU",
        selected + "+" + dependencies + " pkgs"};
    // Roughly 34 columns are taken by the two buttons and spacing.
    const std::size_t room = static_cast<std::size_t>(std::max(0, width - 34));
    for (const std::string &variant : variants)
    {
        if (variant.size() <= room)
        {
            return variant;
        }
    }
    return variants.back();
}

/// @brief Tells whether the package inspector pane is shown.
///
/// @return The user's choice, or whether the terminal is at least 100 columns wide.
/// @throws None.
bool ConfigMenu::Session::info_pane_visible() const
{
    return info_pane_auto_ ? Terminal::Size().dimx >= 100 : show_info_pane_;
}

/// @brief Tells whether a text field has focus, so letter shortcuts must be typed instead.
///
/// @return True while the text dialog, the search dialog, or the Commands value dialog is open.
/// @throws None.
bool ConfigMenu::Session::text_input_focused() const
{
    return show_text_modal_ || show_search_modal_ || commands_page_->editing();
}

/// @brief Handles global configurator shortcuts before forwarding other events.
///
/// @details Open dialogs take every key first; then the Commands tab (which
/// leaves tab keys, F10, and Esc in its command list to the configurator; Ctrl+S
/// comes before it), F10, the settings-page Back keys, the package-browser Esc and Backspace,
/// tab switching, search, details, and the package-browser letter keys.
///
/// @param event Keyboard or terminal event received by the configurator.
/// @return True when the event is consumed by a global shortcut.
/// @throws None.
bool ConfigMenu::Session::handle_event(const Event &event)
{
    commands_page_->poll();
    if (!event.is_mouse() && event != Event::Custom)
    {
        notice_.clear();
    }
    if (show_quit_confirm_ || show_selection_modal_ || show_text_modal_ || show_revision_list_ ||
        show_cpu_picker_ || show_search_modal_ || show_symbol_info_)
    {
        return handle_dialog_event(event);
    }
    if (event == Event::CtrlS)
    {
        save_without_exit();
        return true;
    }
    if (active_main_page_ == kCommandsMainPage && handle_commands_event(event))
    {
        return true;
    }
    if (event == Event::F10)
    {
        save_and_exit();
        return true;
    }
    return handle_navigation_key(event);
}

/// @brief Handles Back, Escape, tab switching, search, and the package-browser keys.
/// @param event Key event (no dialog is open, Commands did not take it).
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_navigation_key(const Event &event)
{
    if (active_main_page_ == 1 && (event == Event::Escape || event == Event::Backspace))
    {
        return handle_settings_back();
    }
    if (event == Event::Escape)
    {
        handle_browser_escape();
        return true;
    }
    if (handle_browser_backspace(event))
    {
        return true;
    }
    if (const int tab = requested_tab(event); tab >= 0)
    {
        switch_to_tab(tab);
        return true;
    }
    if (event == Event::Character('/') && !text_input_focused())
    {
        focused_book_ = active_book_;
        active_main_page_ = 0;
        show_search_modal_ = true;
        search_box_->TakeFocus();
        return true;
    }
    if (active_main_page_ == 0 && !text_input_focused() && event == Event::Character('?') &&
        open_details())
    {
        return true;
    }
    if (active_main_page_ == 0 && !text_input_focused() && handle_browser_key(event))
    {
        return true;
    }
    if (active_main_page_ == 0 && handle_browser_toggles(event))
    {
        return true;
    }
    return handle_folder_arrows(event);
}

/// @brief Sends a key to the Commands page; Esc and Backspace it leaves return to the browser.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_commands_event(const Event &event)
{
    if (commands_page_->handle_event(event))
    {
        return true;
    }
    if (event == Event::Escape || event == Event::Backspace)
    {
        active_main_page_ = 0;
        focused_book_ = active_book_;
        package_tabs_->TakeFocus();
        return true;
    }
    return false;
}

/// @brief Sends a key to the open dialog or overlay, topmost first.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_dialog_event(const Event &event)
{
    if (show_quit_confirm_)
    {
        return handle_quit_confirm(event);
    }
    if (show_selection_modal_)
    {
        return handle_selection_modal(event);
    }
    if (show_text_modal_)
    {
        return handle_text_modal(event);
    }
    if (show_revision_list_)
    {
        return handle_revision_list(event);
    }
    if (show_cpu_picker_)
    {
        return handle_cpu_picker(event);
    }
    if (show_search_modal_)
    {
        return handle_search_modal(event);
    }
    return handle_details_view(event);
}

/// @brief Handles keys while the quit confirmation is open.
///
/// @param event Key event.
/// @return Always true; the dialog takes every key.
/// @throws None.
bool ConfigMenu::Session::handle_quit_confirm(const Event &event)
{
    if (event == Event::Character('y') || event == Event::Character('Y'))
    {
        show_quit_confirm_ = false;
        cancel_and_exit();
    }
    else if (event == Event::Character('s') || event == Event::Character('S') ||
             event == Event::F10 || event == Event::Return)
    {
        show_quit_confirm_ = false;
        save_and_exit();
    }
    else if (event == Event::Character('n') || event == Event::Character('N') ||
             event == Event::Escape || event == Event::Character('q'))
    {
        show_quit_confirm_ = false;
    }
    return true;
}

/// @brief Handles every key while a choice dialog is open.
///
/// @details Esc and q cancel, Space applies, other keys go to the dialog's menu.
///
/// @param event Key event.
/// @return True: the dialog consumes every key.
/// @throws None.
bool ConfigMenu::Session::handle_selection_modal(const Event &event)
{
    if (event == Event::Escape || event == Event::Character('q'))
    {
        close_selection_modal();
        return true;
    }
    if (event == Event::Character(' '))
    {
        apply_selection_modal_choice();
        return true;
    }
    // The dialog keeps every key: an arrow past the last entry must not move
    // the focus to the page or to the Save button behind it.
    if (!selection_modal_events_->Focused())
    {
        selection_modal_events_->TakeFocus();
    }
    selection_modal_events_->OnEvent(event);
    return true;
}

/// @brief Handles Esc, Enter, Down, and Tab while the search dialog is open.
///
/// @param event Key event.
/// @return True when consumed; other keys go to the search field.
/// @throws None.
bool ConfigMenu::Session::handle_search_modal(const Event &event)
{
    if (event == Event::Escape)
    {
        browser_.clear_search();
        show_search_modal_ = false;
        package_tabs_->TakeFocus();
        return true;
    }
    if (event == Event::Return || event == Event::ArrowDown)
    {
        show_search_modal_ = false;
        browser_.selected_indexes[static_cast<std::size_t>(active_book_)] = 0;
        package_tabs_->TakeFocus();
        return true;
    }
    return event == Event::Tab || event == Event::TabReverse;
}

/// @brief Closes or scrolls the package details view.
///
/// @param event Key event.
/// @return Always true; the view takes every key.
/// @throws None.
bool ConfigMenu::Session::handle_details_view(const Event &event)
{
    if (event == Event::Escape || event == Event::Character('q') || event == Event::Character('?'))
    {
        show_symbol_info_ = false;
        return true;
    }

    const std::size_t page =
        static_cast<std::size_t>(std::max(1, std::max(8, Terminal::Size().dimy - 2) - 6));
    const std::size_t maximum_scroll =
        symbol_info_row_count_ > page ? symbol_info_row_count_ - page : 0;
    if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        symbol_info_scroll_ = std::min(symbol_info_scroll_ + 1, maximum_scroll);
    }
    else if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        symbol_info_scroll_ -= symbol_info_scroll_ > 0 ? 1 : 0;
    }
    else if (event == Event::PageDown || event == Event::Character(' '))
    {
        symbol_info_scroll_ = std::min(symbol_info_scroll_ + page, maximum_scroll);
    }
    else if (event == Event::PageUp)
    {
        symbol_info_scroll_ -= std::min(symbol_info_scroll_, page);
    }
    else if (event == Event::Home || event == Event::Character('g'))
    {
        symbol_info_scroll_ = 0;
    }
    else if (event == Event::End || event == Event::Character('G'))
    {
        symbol_info_scroll_ = maximum_scroll;
    }
    return true;
}

/// @brief Handles Esc and Backspace on a settings page: back to the menu, then the browser.
///
/// @return False while a text input has focus (the input gets the key), else true.
/// @throws None.
bool ConfigMenu::Session::handle_settings_back()
{
    if (text_input_focused())
    {
        return false;
    }
    if (active_settings_page_ > 0)
    {
        active_settings_page_ = 0;
        focus_settings_main_menu();
    }
    else
    {
        active_main_page_ = 0;
        focused_book_ = active_book_;
        package_tabs_->TakeFocus();
    }
    return true;
}

/// @brief Handles Esc in the package browser: clear the filter, leave the
///        selected-only view, go up a folder, or ask before quitting.
///
/// @throws None.
void ConfigMenu::Session::handle_browser_escape()
{
    if (!browser_.search_query.empty())
    {
        browser_.clear_search();
    }
    else if (browser_.show_selected_only)
    {
        browser_.show_selected_only = false;
        browser_.rebuild_lists();
    }
    else if (!browser_.navigation_stacks[static_cast<std::size_t>(active_book_)].empty())
    {
        browser_.navigate_up(static_cast<std::size_t>(active_book_));
    }
    else
    {
        show_quit_confirm_ = true; // never discard work on a stray Esc
    }
}

/// @brief Handles Backspace in the package browser: clear the filter, go up
///        a folder, or leave the selected-only view.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_browser_backspace(const Event &event)
{
    if (event != Event::Backspace || active_main_page_ != 0 || text_input_focused())
    {
        return false;
    }
    const auto book_index = static_cast<std::size_t>(active_book_);
    if (!browser_.search_query.empty())
    {
        browser_.clear_search();
        return true;
    }
    if (!browser_.navigation_stacks[book_index].empty())
    {
        browser_.navigate_up(book_index);
        return true;
    }
    if (browser_.show_selected_only)
    {
        browser_.show_selected_only = false;
        browser_.rebuild_lists();
        return true;
    }
    return false;
}

/// @brief Maps F1-F7, and 1-7 outside text inputs, to a top navigation tab.
///
/// @param event Key event.
/// @return Tab index (5 is Settings, 6 is Commands), or -1.
/// @throws None.
int ConfigMenu::Session::requested_tab(const Event &event) const
{
    const std::vector<Event> function_keys = {Event::F1, Event::F2, Event::F3, Event::F4,
                                              Event::F5, Event::F6, Event::F7};
    for (std::size_t tab = 0; tab < function_keys.size(); ++tab)
    {
        if (event == function_keys[tab])
        {
            return static_cast<int>(tab);
        }
    }
    if (text_input_focused())
    {
        return -1;
    }
    for (int tab = 0; tab <= kCommandsTab; ++tab)
    {
        if (event == Event::Character(static_cast<char>('1' + tab)))
        {
            return tab;
        }
    }
    return -1;
}

/// @brief Shows a book's package list, the Settings Main Menu, or the Commands page.
///
/// @param tab Top navigation tab index.
/// @throws None.
void ConfigMenu::Session::switch_to_tab(int tab)
{
    focused_book_ = tab;
    if (tab == kCommandsTab)
    {
        active_main_page_ = kCommandsMainPage;
    }
    else if (tab == kSettingsTab)
    {
        last_settings_category_ = 0;
        active_main_page_ = 1;
        active_settings_page_ = 0;
        focus_settings_main_menu();
    }
    else
    {
        active_book_ = tab;
        active_main_page_ = 0;
        package_tabs_->TakeFocus();
    }
}

/// @brief Opens the details view of the focused package, member, or group.
///
/// @return True when a details view was opened.
/// @throws None.
bool ConfigMenu::Session::open_details()
{
    const auto book_index = static_cast<std::size_t>(active_book_);
    const int selected_index = browser_.selected_indexes[book_index];
    if (selected_index < 0 ||
        std::cmp_greater_equal(selected_index, browser_.menu_entries[book_index].size()))
    {
        return false;
    }
    const PackageMenuEntry &entry =
        browser_.menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    const bool group_folder =
        entry.is_submenu && entry.submenu != nullptr && entry.submenu->is_group();
    if (entry.is_back || (entry.is_submenu && !group_folder) ||
        entry.package_index >= available_packages_.size())
    {
        return false;
    }
    const auto &package = available_packages_[entry.package_index];
    if (entry.subpackage_index >= 0)
    {
        symbol_info_lines_ =
            format_member_info_lines(browser_, package, entry.package_index,
                                     static_cast<std::size_t>(entry.subpackage_index));
    }
    else
    {
        symbol_info_lines_ = format_package_info_lines(browser_, package);
        const auto &members = browser_.members_of(entry.package_index);
        if (!members.empty())
        {
            symbol_info_lines_.push_back("Packages in this group (" +
                                         std::to_string(members.size()) + "):");
            for (const auto &member : members)
            {
                symbol_info_lines_.push_back(
                    std::string(browser_.is_member_selected(package, member) ? "  [X] "
                                                                             : "  [ ] ") +
                    member.label);
            }
        }
    }
    symbol_info_scroll_ = 0;
    show_symbol_info_ = true;
    return true;
}

/// @brief Handles the package-browser letter keys: inspector scrolling,
///        a/n, g, j/k, l/h, and G.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_browser_key(const Event &event)
{
    const auto book_index = static_cast<std::size_t>(active_book_);
    if (info_pane_visible() && (event == Event::Character('J') || event == Event::Character('K') ||
                                event == Event::Character(']') || event == Event::Character('[')))
    {
        // Scroll the inspector pane: J/K by line, ] / [ by page.
        const int page = std::max(1, inspector_view_box_.y_max - inspector_view_box_.y_min);
        const int delta = event == Event::Character('J')   ? 1
                          : event == Event::Character('K') ? -1
                          : event == Event::Character(']') ? page
                                                           : -page;
        inspector_scroll_ = std::clamp(inspector_scroll_ + delta, 0, inspector_max_scroll_);
        return true;
    }
    if (event == Event::Character('a') || event == Event::Character('n'))
    {
        (void)browser_.set_folder_selected(book_index, event == Event::Character('a'));
        return true;
    }
    if (event == Event::Character('g'))
    {
        const int selected_index = browser_.selected_indexes[book_index];
        if (selected_index >= 0 &&
            std::cmp_less(selected_index, browser_.menu_entries[book_index].size()))
        {
            const PackageMenuEntry &entry =
                browser_.menu_entries[book_index][static_cast<std::size_t>(selected_index)];
            if (!entry.is_back && !entry.is_submenu)
            {
                (void)browser_.jump_to_package(book_index, entry.package_index,
                                               entry.subpackage_index);
            }
        }
        return true;
    }
    if (event == Event::Character('j') || event == Event::Character('k'))
    {
        const int entry_count = static_cast<int>(browser_.display_labels[book_index].size());
        if (entry_count > 0)
        {
            const int delta = event == Event::Character('j') ? 1 : -1;
            browser_.selected_indexes[book_index] =
                std::clamp(browser_.selected_indexes[book_index] + delta, 0, entry_count - 1);
        }
        return true;
    }
    if (event == Event::Character('l'))
    {
        (void)browser_.open_selected_folder(book_index);
        return true;
    }
    if (event == Event::Character('h'))
    {
        if (browser_.search_query.empty() && !browser_.show_selected_only &&
            !browser_.navigation_stacks[book_index].empty())
        {
            browser_.navigate_up(book_index);
        }
        return true;
    }
    if (event == Event::Character('G'))
    {
        browser_.selected_indexes[book_index] =
            browser_.display_labels[book_index].empty()
                ? 0
                : static_cast<int>(browser_.display_labels[book_index].size() - 1);
        return true;
    }
    return false;
}

/// @brief Handles `s` (selected-only view) and `i`/F9 (inspector) in the package browser.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_browser_toggles(const Event &event)
{
    if (event == Event::Character('s') && !text_input_focused())
    {
        browser_.show_selected_only = !browser_.show_selected_only;
        browser_.rebuild_lists();
        return true;
    }
    if (event == Event::F9 || (event == Event::Character('i') && !text_input_focused()))
    {
        show_info_pane_ = !info_pane_visible();
        info_pane_auto_ = false;
        return true;
    }
    return false;
}

/// @brief Handles Left (parent folder) and Right (open folder) in an unfiltered package list.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_folder_arrows(const Event &event)
{
    if (text_input_focused() || active_main_page_ != 0 || !browser_.search_query.empty() ||
        !package_tabs_->Focused())
    {
        return false;
    }
    const auto book_index = static_cast<std::size_t>(active_book_);
    if (event == Event::ArrowLeft && !browser_.navigation_stacks[book_index].empty())
    {
        browser_.navigate_up(book_index);
        return true;
    }
    return event == Event::ArrowRight && browser_.open_selected_folder(book_index);
}
} // namespace alfs::tui
