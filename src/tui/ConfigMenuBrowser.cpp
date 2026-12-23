#include "alfs/core/BookSource.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Creates one package list page per book tab.
///
/// @return Package pages in book-tab order.
/// @throws None.
Components ConfigMenu::Session::build_package_pages()
{
    Components package_pages;
    for (std::size_t book_index = 0; book_index < browser_.package_trees.size(); ++book_index)
    {
        package_pages.push_back(make_package_page(book_index));
    }
    return package_pages;
}

/// @brief Creates the package menu of one book with Enter and Space handling.
///
/// @param book_index Book tab index.
/// @return The package browser page of the book.
/// @throws None.
Component ConfigMenu::Session::make_package_page(std::size_t book_index)
{
    MenuOption menu_opt;
    menu_opt.focused_entry = &browser_.selected_indexes[book_index];
    menu_opt.entries_option.transform = mc_menu_entry;
    menu_opt.on_enter = [this, book_index]
    {
        activate_package_entry(book_index);
    };
    auto pkg_menu = Menu(&browser_.display_labels[book_index],
                         &browser_.selected_indexes[book_index], menu_opt);
    auto pkg_menu_events = CatchEvent(pkg_menu,
                                      [this, book_index](const Event &event)
                                      {
                                          if (event != Event::Character(' '))
                                          {
                                              return false;
                                          }
                                          return toggle_package_entry(book_index);
                                      });
    auto page_content = Container::Vertical({pkg_menu_events});
    /// @brief Renders one book's package list and its optional package inspector pane.
    return Renderer(page_content, [this, book_index, pkg_menu_events]
                    { return render_package_page(book_index, pkg_menu_events); });
}

/// @brief Handles Enter on a package list entry: go back, open a folder, or toggle.
///
/// @param book_index Book tab index.
/// @throws None.
void ConfigMenu::Session::activate_package_entry(std::size_t book_index)
{
    const int selected_index = browser_.selected_indexes[book_index];
    if (selected_index < 0 ||
        std::cmp_greater_equal(selected_index, browser_.menu_entries[book_index].size()))
    {
        return;
    }
    const PackageMenuEntry entry =
        browser_.menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    if (entry.is_back)
    {
        browser_.navigate_up(book_index);
    }
    else if (entry.is_submenu)
    {
        browser_.open_selected_folder(book_index);
    }
    else if (entry.subpackage_index >= 0)
    {
        browser_.toggle_member(available_packages_[entry.package_index],
                               static_cast<std::size_t>(entry.subpackage_index));
    }
    else
    {
        browser_.toggle_package(available_packages_[entry.package_index]);
    }
}

/// @brief Handles Space on a package list entry: toggle a package, member, group, or folder.
///
/// @param book_index Book tab index.
/// @return Always true; Space is consumed by the package list.
/// @throws None.
bool ConfigMenu::Session::toggle_package_entry(std::size_t book_index)
{
    const int selected_index = browser_.selected_indexes[book_index];
    if (selected_index < 0 ||
        std::cmp_greater_equal(selected_index, browser_.menu_entries[book_index].size()))
    {
        return true;
    }
    const PackageMenuEntry entry =
        browser_.menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    if (entry.is_back)
    {
        return true;
    }
    if (entry.is_submenu && entry.submenu != nullptr)
    {
        // Space on a folder or grouped package toggles everything in it.
        if (entry.submenu->is_group())
        {
            browser_.toggle_package(available_packages_[entry.submenu->group_package_index]);
        }
        else
        {
            (void)browser_.set_folder_selected(book_index,
                                               browser_.folder_selection(entry.submenu).second !=
                                                   SelectionState::Full);
        }
        return true;
    }
    if (entry.subpackage_index >= 0)
    {
        browser_.toggle_member(available_packages_[entry.package_index],
                               static_cast<std::size_t>(entry.subpackage_index));
        return true;
    }
    browser_.toggle_package(available_packages_[entry.package_index]);
    return true;
}

/// @brief Renders one book's package list and, when visible, the inspector pane.
///
/// @param book_index Book tab index.
/// @param package_menu Package menu of the book.
/// @return The package browser view of the book.
/// @throws None.
Element ConfigMenu::Session::render_package_page(std::size_t book_index,
                                                 const Component &package_menu)
{
    const Element left_pane = render_package_list(book_index, package_menu);
    if (!info_pane_visible())
    {
        return left_pane | flex | kMcPanelBackground;
    }
    return hbox({left_pane, render_inspector(book_index)}) | flex | kMcPanelBackground;
}

/// @brief Renders the package list with scroll indicators when it overflows.
///
/// @param book_index Book tab index.
/// @param package_menu Package menu of the book.
/// @return Left pane of the package page.
/// @throws None.
Element ConfigMenu::Session::render_package_list(std::size_t book_index,
                                                 const Component &package_menu)
{
    Element list_content;
    if (browser_.display_labels[book_index].empty())
    {
        const std::string empty_message =
            browser_.show_selected_only && browser_.search_query.empty()
                ? "No selected or implied packages in this book."
            : browser_.search_query.empty() && !browser_.show_selected_only
                ? "No packages in this section."
                : "No packages match the search.";
        list_content = vbox({text(empty_message),
                             text("Use the book structure or search to find packages.") | dim});
    }
    else
    {
        list_content =
            package_menu->Render() | vscroll_indicator | frame | flex | kMcPanelBackground;
    }

    // The pane height comes from the previous frame (reflect); before
    // the first frame, fall back to the fixed chrome around the list:
    // window frame (2), top bar (1), action row (1), hint row (1),
    // bottom separator (1), package-browser frame (2), book header (1).
    // The two scroll indicator rows are subtracted only when shown.
    const int entry_count = static_cast<int>(browser_.display_labels[book_index].size());
    const Box &pane_box = list_pane_boxes_[book_index];
    const int measured_rows = pane_box.y_max - pane_box.y_min + 1;
    const int fitting_rows =
        measured_rows > 0 ? measured_rows : std::max(1, Terminal::Size().dimy - 9);
    const bool list_overflows = entry_count > fitting_rows;
    const int visible_rows = list_overflows ? std::max(1, fitting_rows - 2) : fitting_rows;
    // FTXUI's frame keeps the focused row centred (clamped at both
    // ends); mirror that so the scroll indicators match the view.
    const int window_start =
        std::clamp(browser_.selected_indexes[book_index] - (visible_rows - 1) / 2, 0,
                   std::max(0, entry_count - visible_rows));
    const bool has_entries_above = list_overflows && window_start > 0;
    const bool has_entries_below = list_overflows && window_start + visible_rows < entry_count;
    if (list_overflows)
    {
        list_content =
            vbox({render_scroll_indicator(
                      has_entries_above,
                      "\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2"),
                  list_content | flex,
                  render_scroll_indicator(has_entries_below,
                                          "\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC"
                                          "\u25BC\u25BC\u25BC")});
    }
    return vbox({list_content | flex}) | reflect(list_pane_boxes_[book_index]) | flex |
           kMcPanelBackground;
}

/// @brief Renders the scrollable package inspector of the focused entry.
///
/// @param book_index Book tab index.
/// @return Right pane of the package page.
/// @throws None.
Element ConfigMenu::Session::render_inspector(std::size_t book_index)
{
    // Inspector width: ~40% of the terminal, 36-100 columns; text
    // rows exclude the border (2) and the scroll bar (1).
    const int inspector_width = std::clamp(Terminal::Size().dimx * 2 / 5, 36, 100);
    Elements lines = inspector_lines(book_index, inspector_width - 3);

    // Vertical scrolling (J/K, [ ]): the frame centres the focus
    // row, so focus the row half a view below the wanted top row.
    const int selected_index = browser_.selected_indexes[book_index];
    const std::string inspector_key = std::to_string(book_index) + ":" +
                                      std::to_string(selected_index) + ":" +
                                      browser_.breadcrumb(book_index);
    if (inspector_key != inspector_scroll_key_)
    {
        inspector_scroll_key_ = inspector_key;
        inspector_scroll_ = 0;
    }
    // The content height comes from its layout requirement: a
    // reflect() box inside the frame is clipped to the visible
    // area when rendered, so it cannot tell how much is hidden.
    const Element inspector_content = vbox(std::move(lines));
    inspector_content->ComputeRequirement();
    const int content_rows = inspector_content->requirement().min_y;
    const int view_rows = inspector_view_box_.y_max - inspector_view_box_.y_min + 1;
    inspector_max_scroll_ = std::max(0, content_rows - std::max(1, view_rows));
    inspector_scroll_ = std::clamp(inspector_scroll_, 0, inspector_max_scroll_);
    const std::string scroll_label =
        inspector_max_scroll_ > 0
            ? " J/K " +
                  std::to_string(inspector_scroll_ * 100 / std::max(1, inspector_max_scroll_)) +
                  "% "
            : std::string();
    return vbox({hbox({text("PACKAGE INSPECTOR") | color(Color::Yellow) | bold, filler(),
                       text(scroll_label) | color(Color::Black) | bgcolor(kMcCyan)}),
                 separator() | color(kMcBorder) | bgcolor(kMcBlue),
                 inspector_content |
                     focusPosition(0, inspector_scroll_ + std::max(0, view_rows - 1) / 2) |
                     vscroll_indicator | yframe | flex | reflect(inspector_view_box_)}) |
           borderStyled(LIGHT, kMcBorder) |
           // ~40% of the width, but never cramped nor wastefully wide.
           size(WIDTH, EQUAL, inspector_width) | kMcPanelBackground;
}

/// @brief Builds the inspector rows of the focused entry.
///
/// @param book_index Book tab index.
/// @param text_width Usable text width in columns.
/// @return Inspector rows.
/// @throws None.
Elements ConfigMenu::Session::inspector_lines(std::size_t book_index, int text_width) const
{
    Elements lines;
    const int selected_index = browser_.selected_indexes[book_index];
    if (selected_index < 0 ||
        std::cmp_greater_equal(selected_index, browser_.menu_entries[book_index].size()))
    {
        lines.push_back(text("Select a folder or package to inspect.") | dim);
        return lines;
    }
    const PackageMenuEntry &entry =
        browser_.menu_entries[book_index][static_cast<std::size_t>(selected_index)];
    if (entry.is_back)
    {
        lines.push_back(text("Back to parent") | color(Color::Yellow) | bold);
        lines.push_back(
            wrapped_text("Current path: " + browser_.breadcrumb(book_index), text_width));
        lines.push_back(
            wrapped_text("Press Enter, Backspace, or Left to return to the parent.", text_width));
    }
    else if (entry.is_submenu && !entry.submenu->is_group())
    {
        append_folder_lines(lines, entry);
        lines.push_back(wrapped_text(
            "Enter/Right opens the folder; Space or a/n selects all or none.", text_width));
    }
    else if (entry.subpackage_index >= 0)
    {
        const auto member_lines = format_member_info_lines(
            browser_, available_packages_[entry.package_index], entry.package_index,
            static_cast<std::size_t>(entry.subpackage_index));
        for (std::size_t line = 0; line < member_lines.size(); ++line)
        {
            Element element = wrapped_text(member_lines[line], text_width);
            if (line == 0)
            {
                element = element | color(Color::Yellow) | bold;
            }
            lines.push_back(element);
        }
    }
    else
    {
        append_package_lines(lines, entry, text_width);
    }
    return lines;
}

/// @brief Adds the folder title, counts, and selection state.
///
/// @param lines Inspector rows to extend.
/// @param entry Folder entry.
/// @throws None.
void ConfigMenu::Session::append_folder_lines(Elements &lines, const PackageMenuEntry &entry) const
{
    const auto [subfolder_count, package_count] = PackageBrowserState::folder_counts(entry.submenu);
    const auto [selection_counts, selection_state] = browser_.folder_selection(entry.submenu);
    lines.push_back(text(entry.submenu->title) | color(Color::Yellow) | bold);
    lines.push_back(text("Subfolders: " + std::to_string(subfolder_count)));
    lines.push_back(text("Buildable packages: " + std::to_string(package_count)));
    lines.push_back(text("Selected: " + std::to_string(selection_counts.first) + " of " +
                         std::to_string(selection_counts.second) +
                         (selection_state == SelectionState::Full      ? "  [*] all"
                          : selection_state == SelectionState::Partial ? "  [~] some"
                                                                       : "")) |
                    color(selection_state == SelectionState::None ? kMcLightCyan : Color::Yellow));
}

/// @brief Adds the package title, estimates, selection state, dependencies, and sources.
///
/// @param lines Inspector rows to extend.
/// @param entry Package or grouped-package entry.
/// @param text_width Usable text width in columns.
/// @throws None.
void ConfigMenu::Session::append_package_lines(Elements &lines, const PackageMenuEntry &entry,
                                               int text_width) const
{
    const auto &pkg = available_packages_[entry.package_index];
    lines.push_back(wrapped_text(PackageBrowserState::package_title(pkg), text_width) |
                    color(Color::Yellow) | bold);
    lines.push_back(wrapped_text("ID: " + pkg.node_id, text_width));
    if (!browser_.members_of(entry.package_index).empty())
    {
        lines.push_back(
            wrapped_text("Grouped package with " +
                             std::to_string(browser_.members_of(entry.package_index).size()) +
                             " packages built in sequence. Enter/Right lists them; "
                             "Space selects or clears the whole group.",
                         text_width) |
            color(Color::CyanLight));
    }
    if (pkg.estimated_sbu > 0.0)
    {
        lines.push_back(
            text("Est. build time: " + format_sbu_estimate(pkg.estimated_sbu) + " SBU"));
    }
    if (pkg.estimated_disk_mb > 0.0)
    {
        lines.push_back(text("Est. disk space: " + format_disk_estimate(pkg.estimated_disk_mb)));
    }
    switch (pkg.context)
    {
    case core::ExecContext::HostCrossUser:
        lines.push_back(text("Context: HostCrossUser"));
        break;
    case core::ExecContext::ChrootRoot:
        lines.push_back(text("Context: ChrootRoot"));
        break;
    case core::ExecContext::ChrootUnprivileged:
        lines.push_back(text("Context: ChrootUnprivileged"));
        break;
    }
    lines.push_back(package_selection_line(pkg, entry.package_index, text_width));
    if (pkg.book == core::BookSource::Custom)
        append_custom_package_lines(lines, pkg, text_width);

    append_dependency_group(lines, pkg, "Required", pkg.dependencies.required, true, text_width);
    append_dependency_group(lines, pkg, "Recommended", pkg.dependencies.recommended, true,
                            text_width);
    append_dependency_group(lines, pkg, "Optional", pkg.dependencies.optional, false, text_width);
    append_dependency_group(lines, pkg, "Runtime", pkg.dependencies.runtime_required, false,
                            text_width);
    append_dependency_group(lines, pkg, "Runtime (recommended)",
                            pkg.dependencies.runtime_recommended, false, text_width);

    lines.push_back(text("Sources and patches:") | bold);
    if (pkg.artifacts.empty())
    {
        lines.push_back(text("  (none)") | dim);
        return;
    }
    for (const auto &artifact : pkg.artifacts)
    {
        lines.push_back(wrapped_text(std::string(artifact.is_patch ? "  Patch: " : "  Source: ") +
                                         artifact.filename,
                                     text_width));
    }
}

const CustomPackageInfoSet &ConfigMenu::Session::custom_package_info() const
{
    const std::string &file = config_.custom_file;
    if (!custom_info_ || custom_info_file_ != file)
    {
        custom_info_ = load_custom_package_info(file);
        custom_info_file_ = file;
    }
    return *custom_info_;
}

void ConfigMenu::Session::append_custom_package_lines(Elements &lines, const core::PackageNode &pkg,
                                                      int text_width) const
{
    const CustomPackageInfoSet &info = custom_package_info();
    if (!info.error.empty())
    {
        lines.push_back(wrapped_text("Custom packages file: " + info.error, text_width) |
                        color(Color::RedLight));
        return;
    }
    const auto found = info.packages.find(pkg.xml_id);
    if (found == info.packages.end())
        return;
    for (const std::string &line : custom_package_info_lines(found->second))
    {
        Element row = wrapped_text(line, text_width);
        if (found->second.needs_update && line.starts_with("Not locked"))
            row = row | color(Color::Yellow);
        lines.push_back(std::move(row));
    }
}

/// @brief Describes why a package is (or is not) part of the build.
///
/// @param pkg Inspected package.
/// @param package_index Index of @p pkg in the loaded packages.
/// @param text_width Usable text width in columns.
/// @return Base, selected, partially selected, pulled-in, or not-selected row.
/// @throws None.
Element ConfigMenu::Session::package_selection_line(const core::PackageNode &pkg,
                                                    std::size_t package_index, int text_width) const
{
    if (pkg.book == core::BookSource::LFS || pkg.book == core::BookSource::MLFS)
    {
        return text("[BASE] Included by profile") | bold;
    }
    if (browser_.package_selection(pkg) == SelectionState::Full)
    {
        return text("[X] Explicitly selected") | color(Color::Yellow) | bold;
    }
    if (browser_.package_selection(pkg) == SelectionState::Partial &&
        !browser_.is_implied(pkg.node_id))
    {
        const auto &members = browser_.members_of(package_index);
        const auto chosen =
            std::count_if(members.begin(), members.end(), [&](const core::GroupMember &member)
                          { return browser_.is_member_selected(pkg, member); });
        return text("[~] Partially selected: " + std::to_string(chosen) + " of " +
                    std::to_string(members.size()) + " packages") |
               color(Color::Yellow) | bold;
    }
    if (browser_.is_implied(pkg.node_id))
    {
        std::string parent_list;
        for (const auto &parent : browser_.required_by_roots(pkg.node_id))
        {
            if (!parent_list.empty())
            {
                parent_list += ", ";
            }
            parent_list += parent;
        }
        return wrapped_text("[DEP] Pulled in by: " + (parent_list.empty()
                                                          ? std::string("dependency closure")
                                                          : parent_list),
                            text_width) |
               color(Color::CyanLight) | bold;
    }
    return text("Not selected") | dim;
}

/// @brief Adds a labeled direct-dependency group to the inspector.
///
/// @param lines Inspector rows to extend.
/// @param pkg Package that declares the dependencies.
/// @param title Group heading.
/// @param dependencies Direct dependency references to display.
/// @param show_when_empty Whether an empty group is shown as "(none)".
/// @param text_width Usable text width in columns.
/// @throws None.
void ConfigMenu::Session::append_dependency_group(Elements &lines, const core::PackageNode &pkg,
                                                  std::string_view title,
                                                  const std::vector<std::string> &dependencies,
                                                  bool show_when_empty, int text_width) const
{
    if (dependencies.empty() && !show_when_empty)
    {
        return;
    }
    lines.push_back(text(std::string(title) + " (" + std::to_string(dependencies.size()) + "):") |
                    bold);
    if (dependencies.empty())
    {
        lines.push_back(text("  (none)") | dim);
        return;
    }
    for (const auto &dependency : dependencies)
    {
        const DependencyStatus status = classify_dependency(browser_, dependency, pkg);
        lines.push_back(hbox({text("  "), text(status.marker) | bold,
                              wrapped_text(status.label, text_width - 6)}) |
                        color(status.color));
    }
}

/// @brief Renders the package browser frame: book header, breadcrumb, filter, and pages.
///
/// @return Package browser view.
/// @throws None.
Element ConfigMenu::Session::render_package_browser()
{
    const auto book_index = static_cast<std::size_t>(active_book_);
    Elements header_rows = {text(" Book: " + book_header(active_book_)) | color(Color::Yellow) |
                            bold};
    const std::string breadcrumb = browser_.breadcrumb(book_index);
    if (!breadcrumb.empty())
    {
        header_rows.push_back(text("  " + breadcrumb) | color(Color::Yellow));
    }
    if (!show_search_modal_ && !browser_.search_query.empty())
    {
        header_rows.push_back(
            text("  [Filter: \"" + browser_.search_query + "\" - Esc/Backspace to clear]") |
            bgcolor(kMcActiveTab) | color(Color::White) | bold);
    }
    header_rows.push_back(filler());
    return vbox({hbox(std::move(header_rows)) | xflex | kMcPanelBackground,
                 package_tabs_->Render() | flex | kMcPanelBackground}) |
           flex | kMcPanelBackground | kMcFrame;
}

/// @brief Returns the base book that the selected base system builds on.
///
/// @return MLFS for the multilib base system, LFS otherwise.
/// @throws None.
core::BookSource ConfigMenu::Session::selected_base_book() const
{
    return base_system_values_[static_cast<std::size_t>(selected_base_system_)] == "mlfs"
               ? core::BookSource::MLFS
               : core::BookSource::LFS;
}

/// @brief Re-parses the base book after the base system changed between LFS and MLFS.
///
/// @details Only the base-book nodes are replaced; BLFS, GLFS, SLFS and
/// custom packages and their selection stay. A missing checkout leaves the
/// base tab empty; a parse error is kept in #base_book_error_ for the header.
/// @param force Re-parse even when the base book did not change (after `fetch`).
/// @throws None.
void ConfigMenu::Session::reload_base_book(bool force)
{
    const core::BookSource base = selected_base_book();
    if (!load_base_book_ || (!force && base == browser_.book_source(0)))
        return;
    std::vector<core::PackageNode> loaded;
    base_book_error_.clear();
    try
    {
        loaded = load_base_book_(book_probe_config());
    }
    catch (const std::exception &error)
    {
        base_book_error_ = error.what();
    }
    std::erase_if(available_packages_,
                  [](const core::PackageNode &package)
                  {
                      return package.book == core::BookSource::LFS ||
                             package.book == core::BookSource::MLFS;
                  });
    available_packages_.insert(available_packages_.begin(), std::make_move_iterator(loaded.begin()),
                               std::make_move_iterator(loaded.end()));
    browser_.reload_packages(base);
}

/// @brief Returns the configuration the books are parsed with: the menu's settings with the
///        profile and init system selected on screen.
/// @return Configuration for a book loader.
/// @throws None.
core::DistroConfig ConfigMenu::Session::book_probe_config() const
{
    core::DistroConfig probe = config_;
    probe.profile =
        compose_profile(base_system_values_[static_cast<std::size_t>(selected_base_system_)],
                        book_focus_values_[static_cast<std::size_t>(selected_book_focus_)]);
    probe.init_system = init_systems_[static_cast<std::size_t>(selected_init_system_)];
    return probe;
}

/// @brief Builds the package browser header text of a book tab.
///
/// @details The base-book tab also names the ABIs and the branch or pinned
/// revision, and says when the book is not fetched or failed to parse.
/// @param book_index Zero-based book tab index.
/// @return Text such as `MLFS (m64+m32, multilib)` or `BLFS`.
/// @throws None.
std::string ConfigMenu::Session::book_header(int book_index) const
{
    const auto index = static_cast<std::size_t>(book_index);
    std::string header = browser_.book_name(index);
    if (index != 0)
        return header;
    const bool mlfs = browser_.book_source(0) == core::BookSource::MLFS;
    const std::string &revision = mlfs ? config_.mlfs_revision : config_.lfs_revision;
    std::string branch = "multilib";
    if (!mlfs)
        branch = config_.lfs_branch.empty() ? "trunk" : config_.lfs_branch;
    header +=
        std::string(mlfs ? " (m64+m32, " : " (") + (revision.empty() ? branch : revision) + ")";
    if (!base_book_error_.empty())
        return header + " - " + base_book_error_;
    const PackageMenuNode &tree = browser_.package_trees[0];
    if (tree.children.empty() && tree.package_indexes.empty())
        header += " - not fetched; run 'alfs-builder fetch'";
    return header;
}
} // namespace alfs::tui
