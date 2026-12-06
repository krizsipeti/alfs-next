#include "alfs/tui/ConfigMenu.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alfs::tui
{
    namespace
    {
        /// @brief Checks whether text contains a case-insensitive substring.
        ///
        /// @param text Text searched for the query.
        /// @param query Substring to locate.
        /// @return True when the query occurs in the text, ignoring letter case.
        bool contains_case_insensitive(std::string_view text, std::string_view query)
        {
            return std::search(
                       text.begin(), text.end(), query.begin(), query.end(),
                       [](unsigned char left, unsigned char right)
                       {
                           return std::tolower(left) == std::tolower(right);
                       }) != text.end();
        }

        const ftxui::Color kMcBlue = ftxui::Color::RGB(24, 68, 156);
        const ftxui::Color kMcCyan = ftxui::Color::RGB(0, 170, 170);
        const ftxui::Color kMcActiveTab = ftxui::Color::RGB(0, 115, 115);
        const ftxui::Color kMcBorder = ftxui::Color::RGB(135, 215, 255);
        const ftxui::Color kMcInput = ftxui::Color::RGB(16, 48, 116);
        const ftxui::Color kMcInputRecessed = ftxui::Color::RGB(14, 42, 102);
        const ftxui::Color kMcLightCyan = ftxui::Color::RGB(175, 238, 255);
        const ftxui::Decorator kMcPanelBackground = ftxui::bgcolor(kMcBlue);
        const ftxui::Decorator kMcFrame =
            ftxui::borderStyled(ftxui::LIGHT, kMcBorder);

        /// @brief Renders package entries with distinct styles for implied dependencies.
        ///
        /// @param state FTXUI state and display label for the package entry.
        /// @return A styled menu row.
        /// @throws None.
        ftxui::Element mc_menu_entry(const ftxui::EntryState &state)
        {
            using namespace ftxui;
            const bool directory =
                state.label.starts_with("[+]") ||
                state.label.starts_with("[..]") ||
                state.label.ends_with("/") ||
                state.label.ends_with("--->") ||
                state.label.starts_with("[BASE]");
            const bool checked =
                state.label.starts_with("[X]") ||
                state.label.starts_with("[*]");
            const bool dependency = state.label.starts_with("[DEP]");
            Color foreground = directory ? Color::White
                              : checked   ? Color::Yellow
                              : dependency ? Color::CyanLight
                                          : kMcLightCyan;
            Color background = kMcBlue;
            if (state.focused)
            {
                foreground = Color::Black;
                background = kMcCyan;
            }

            Element entry = hbox({text(state.label), filler()}) |
                            color(foreground) | bgcolor(background) | xflex;
            if (state.focused || directory || checked || dependency)
                entry |= bold;
            if (dependency && !state.focused)
                entry |= dim;
            return entry;
        }

        /// @brief Renders a book tab with its numeric navigation shortcut emphasized.
        ///
        /// @param state FTXUI state and label for the tab being rendered.
        /// @return A styled tab element with the shortcut key highlighted.
        /// @throws None.
        ftxui::Element mc_book_tab(const ftxui::EntryState &state)
        {
            using namespace ftxui;
            Element label = hbox({
                text(" " + state.label.substr(0, 1)) | color(Color::Yellow) | bold,
                text(state.label.substr(1))});
            if (state.focused)
                return hbox({text(" [ "), label, text(" ] ")}) |
                       bgcolor(kMcBlue) | color(Color::Yellow) | bold;
            if (state.active)
                return hbox({text(" *"), label, text("* ")}) |
                       bgcolor(kMcActiveTab) | color(Color::White) | bold;
            return hbox({text("  "), label, text("  ")}) |
                   bgcolor(kMcCyan) | color(Color::Black);
        }

        ftxui::InputOption mc_input_option()
        {
            ftxui::InputOption option;
            option.transform = [](ftxui::InputState state)
            {
                state.element |= ftxui::color(
                    state.focused ? ftxui::Color::Yellow : ftxui::Color::CyanLight);
                state.element |= ftxui::bgcolor(
                    state.focused ? kMcBlue : kMcInputRecessed);
                if (state.focused)
                    state.element |= ftxui::bold;
                return state.element;
            };
            return option;
        }

        ftxui::RadioboxOption mc_radiobox_option()
        {
            ftxui::RadioboxOption option;
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element entry = hbox({
                    text(state.state ? "(*) " : "( ) "),
                    text(state.label),
                    filler()});
                entry |= color(state.focused ? Color::Black
                                   : state.state ? Color::Yellow : Color::White);
                entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
                if (state.focused || state.state)
                    entry |= bold;
                return entry;
            };
            return option;
        }

        ftxui::CheckboxOption mc_checkbox_option()
        {
            ftxui::CheckboxOption option;
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element entry = hbox({
                    text(state.state ? "[X] " : "[ ] "),
                    text(state.label),
                    filler()});
                entry |= color(state.focused ? Color::Black
                                   : state.state ? Color::Yellow : Color::White);
                entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
                if (state.focused || state.state)
                    entry |= bold;
                return entry;
            };
            return option;
        }

        ftxui::ButtonOption mc_action_button_option()
        {
            ftxui::ButtonOption option;
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element button = text(" " + state.label + " ");
                if (state.focused)
                    return button | bgcolor(kMcCyan) | color(Color::Black) | bold;
                return button | bgcolor(kMcInput) | color(Color::White);
            };
            return option;
        }
    } // namespace

    /// @brief Runs the interactive package and distribution configuration interface.
    ///
    /// @param config Configuration edited by the user.
    /// @param available_packages Parsed packages available for selection.
    /// @return True when the user confirms the configuration.
    bool ConfigMenu::run(
        core::DistroConfig &config,
        const std::vector<core::PackageNode> &available_packages)
    {
        using namespace ftxui;
        auto screen = ScreenInteractive::Fullscreen();
        bool saved = false;
        bool show_info_pane = Terminal::Size().dimx >= 100;
        bool show_selected_only = false;
        std::string distro_name = config.name;
        std::string target_arch = config.target_arch;
        std::string jobs_text = std::to_string(config.jobs);
        std::string hostname = config.hostname;
        std::string timezone = config.timezone;
        std::string locale = config.locale;
        std::string keymap = config.keymap;
        std::string paper_size = config.paper_size;
        std::string kernel_config = config.kernel_config;
        std::string root_device = config.root_device;
        std::string root_fstype = config.root_fstype;
        std::string config_error;
        const std::array<std::string, 7> profiles = {
            "lfs", "mlfs", "blfs-lfs", "blfs-mlfs", "glfs", "slfs-lfs", "slfs-mlfs"};
        const std::vector<std::string> profile_labels = {
            "LFS", "MLFS (multilib)",
            "BLFS (LFS base)", "BLFS (MLFS base)",
            "GLFS (MLFS base)",
            "SLFS (LFS base)", "SLFS (MLFS base)"};
        const std::array<std::string, 2> init_systems = {"systemd", "sysv"};
        const auto configured_profile = std::find(profiles.begin(), profiles.end(), config.profile);
        int selected_profile = configured_profile == profiles.end()
                                   ? 0
                                   : static_cast<int>(configured_profile - profiles.begin());
        int selected_init_system = config.init_system == "sysv" ? 1 : 0;
        auto profile_selector = Radiobox(
            profile_labels, &selected_profile, mc_radiobox_option());
        auto init_system_selector = Radiobox(
            std::vector<std::string>{"systemd", "sysv"}, &selected_init_system,
            mc_radiobox_option());
        auto name_input = Input(&distro_name, "Distribution name", mc_input_option());
        auto architecture_input = Input(&target_arch, "Target architecture", mc_input_option());
        auto jobs_input = Input(&jobs_text, "Jobs", mc_input_option());
        PackageBrowserState browser(
            available_packages,
            config.selected_packages,
            config.include_recommended,
            config.include_optional);

        std::unordered_set<std::string> selected_set;
        for (const auto &selected : config.selected_packages)
        {
            if (!selected.starts_with("lfs:") && !selected.starts_with("mlfs:"))
                selected_set.insert(selected);
        }
        struct PackageMenuNode
        {
            std::string title;
            std::vector<PackageMenuNode> children;
            std::vector<size_t> package_indexes;
        };
        struct MenuEntry
        {
            const PackageMenuNode *submenu = nullptr;
            size_t package_index = 0;
            bool is_submenu = false;
            bool is_back = false;
        };

        std::string search_query;
        std::unordered_set<std::string> implied_set;
        std::unordered_map<std::string, std::unordered_set<std::string>> required_by;
        const std::array<core::BookSource, 5> book_sources = {
            core::BookSource::LFS,
            core::BookSource::MLFS,
            core::BookSource::BLFS,
            core::BookSource::GLFS,
            core::BookSource::SLFS};
        const std::vector<std::string> book_names = {"LFS", "MLFS", "BLFS", "GLFS", "SLFS"};
        std::vector<std::string> book_tab_labels = {
            "1:LFS", "2:MLFS", "3:BLFS", "4:GLFS", "5:SLFS"};
        std::array<PackageMenuNode, 5> package_trees;
        std::array<std::vector<const PackageMenuNode *>, 5> navigation_stacks;
        std::array<std::vector<MenuEntry>, 5> menu_entries;
        std::array<std::vector<std::string>, 5> display_labels;
        std::array<int, 5> selected_indexes = {};
        int active_book = 0;
        std::unordered_map<std::string, size_t> package_indexes_by_node_id;
        std::unordered_map<std::string, std::vector<size_t>> package_indexes_by_xml_id;
        for (size_t package_index = 0; package_index < available_packages.size(); ++package_index)
        {
            const auto &pkg = available_packages[package_index];
            if (!pkg.buildable)
                continue;
            package_indexes_by_node_id.emplace(pkg.node_id, package_index);
            package_indexes_by_xml_id[pkg.xml_id].push_back(package_index);
        }

        for (size_t package_index = 0; package_index < available_packages.size(); ++package_index)
        {
            const auto &pkg = available_packages[package_index];
            if (!pkg.buildable)
                continue;
            const auto book_index = static_cast<size_t>(
                std::find(book_sources.begin(), book_sources.end(), pkg.book) - book_sources.begin());
            if (book_index >= package_trees.size())
                continue;

            PackageMenuNode *folder = &package_trees[book_index];
            for (const auto &title : pkg.menu_path)
            {
                auto child = std::find_if(
                    folder->children.begin(), folder->children.end(),
                    [&](const PackageMenuNode &candidate) { return candidate.title == title; });
                if (child == folder->children.end())
                {
                    folder->children.push_back({title, {}, {}});
                    child = std::prev(folder->children.end());
                }
                folder = &*child;
            }
            folder->package_indexes.push_back(package_index);
        }

        auto package_title = [](const core::PackageNode &pkg)
        {
            return pkg.name.empty() ? pkg.xml_id : pkg.name;
        };

        /// @brief Resolves a package dependency reference using node IDs and book-local XML IDs.
        ///
        /// @param reference Fully qualified node ID or unprefixed package XML ID.
        /// @param source Package whose book is preferred for an unprefixed reference, if any.
        /// @return The matching buildable package, or nullptr when no unambiguous match exists.
        /// @throws None.
        auto resolve_package_reference = [&](std::string_view reference,
                                             const core::PackageNode *source)
            -> const core::PackageNode *
        {
            const auto node_match = package_indexes_by_node_id.find(std::string(reference));
            if (node_match != package_indexes_by_node_id.end())
                return &available_packages[node_match->second];
            if (reference.find(':') != std::string_view::npos)
                return nullptr;

            const auto xml_matches = package_indexes_by_xml_id.find(std::string(reference));
            if (xml_matches == package_indexes_by_xml_id.end())
                return nullptr;

            if (source)
            {
                for (const size_t index : xml_matches->second)
                {
                    if (available_packages[index].book == source->book)
                        return &available_packages[index];
                }
            }
            if (xml_matches->second.size() == 1)
                return &available_packages[xml_matches->second.front()];

            for (const size_t index : xml_matches->second)
            {
                const auto &candidate = available_packages[index];
                if (candidate.book == core::BookSource::LFS ||
                    candidate.book == core::BookSource::MLFS)
                    return &candidate;
            }
            return nullptr;
        };

        /// @brief Recomputes implied packages and the selected roots that require each package.
        ///
        /// @return None.
        /// @throws None.
        auto recompute_implied = [&]
        {
            implied_set.clear();
            required_by.clear();
            for (const auto &selected_id : selected_set)
            {
                const auto *root = resolve_package_reference(selected_id, nullptr);
                if (!root)
                    continue;

                const auto root_index = package_indexes_by_node_id.at(root->node_id);
                std::vector<size_t> pending = {root_index};
                std::unordered_set<size_t> visited = {root_index};
                while (!pending.empty())
                {
                    const size_t current_index = pending.back();
                    pending.pop_back();
                    const auto &current = available_packages[current_index];
                    auto follow_dependencies = [&](const std::vector<std::string> &references)
                    {
                        for (const auto &reference : references)
                        {
                            const auto *dependency =
                                resolve_package_reference(reference, &current);
                            if (!dependency)
                                continue;

                            required_by[dependency->node_id].insert(root->node_id);
                            if (!selected_set.contains(dependency->node_id))
                                implied_set.insert(dependency->node_id);

                            const size_t dependency_index =
                                package_indexes_by_node_id.at(dependency->node_id);
                            if (visited.insert(dependency_index).second)
                                pending.push_back(dependency_index);
                        }
                    };

                    follow_dependencies(current.dependencies.required);
                    if (config.include_recommended)
                        follow_dependencies(current.dependencies.recommended);
                    if (config.include_optional)
                        follow_dependencies(current.dependencies.optional);
                }
            }
        };

        /// @brief Builds a display path from a package's menu hierarchy.
        ///
        /// @param pkg Package whose menu path is formatted.
        /// @return Slash-separated menu path, or an empty string for a root package.
        /// @throws None.
        auto package_path = [](const core::PackageNode &pkg)
        {
            std::string path;
            for (const auto &title : pkg.menu_path)
            {
                if (!path.empty())
                    path += " / ";
                path += title;
            }
            return path;
        };

        /// @brief Returns the marker used to distinguish base, explicit, and implied packages.
        ///
        /// @param pkg Package whose selection state is displayed.
        /// @return The appropriate package-list marker.
        /// @throws None.
        auto package_marker = [&](const core::PackageNode &pkg)
        {
            if (pkg.book == core::BookSource::LFS ||
                pkg.book == core::BookSource::MLFS)
                return std::string("[BASE] ");
            if (selected_set.contains(pkg.node_id))
                return std::string("[X] ");
            if (implied_set.contains(pkg.node_id))
                return std::string("[DEP] ");
            return std::string("[ ] ");
        };

        /// @brief Recomputes dependency state and rebuilds package lists and tab labels.
        ///
        /// @return None.
        /// @throws None.
        auto rebuild_lists = [&]
        {
            recompute_implied();
            std::array<size_t, 5> selected_counts = {};
            for (const auto &pkg : available_packages)
            {
                if (!selected_set.contains(pkg.node_id) ||
                    pkg.book == core::BookSource::LFS ||
                    pkg.book == core::BookSource::MLFS)
                    continue;

                const auto book = std::find(book_sources.begin(), book_sources.end(), pkg.book);
                if (book != book_sources.end())
                    ++selected_counts[static_cast<size_t>(book - book_sources.begin())];
            }
            for (size_t book_index = 0; book_index < book_names.size(); ++book_index)
            {
                book_tab_labels[book_index] =
                    std::to_string(book_index + 1) + ":" + book_names[book_index];
                if (selected_counts[book_index] > 0)
                    book_tab_labels[book_index] +=
                        "(" + std::to_string(selected_counts[book_index]) + ")";
            }

            for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
            {
                menu_entries[book_index].clear();
                display_labels[book_index].clear();

                if (search_query.empty() && !show_selected_only)
                {
                    const PackageMenuNode *folder = &package_trees[book_index];
                    if (!navigation_stacks[book_index].empty())
                    {
                        folder = navigation_stacks[book_index].back();
                        menu_entries[book_index].push_back({nullptr, 0, false, true});
                        display_labels[book_index].push_back("[..] Back to parent");
                    }
                    for (const auto &child : folder->children)
                    {
                        menu_entries[book_index].push_back({&child, 0, true});
                        display_labels[book_index].push_back("[+] " + child.title);
                    }

                    for (const size_t package_index : folder->package_indexes)
                    {
                        const auto &pkg = available_packages[package_index];
                        menu_entries[book_index].push_back({nullptr, package_index, false});
                        display_labels[book_index].push_back(
                            package_marker(pkg) + package_title(pkg));
                    }
                }
                else
                {
                    for (size_t package_index = 0; package_index < available_packages.size(); ++package_index)
                    {
                        const auto &pkg = available_packages[package_index];
                        if (!pkg.buildable || pkg.book != book_sources[book_index])
                            continue;
                        if (show_selected_only &&
                            !selected_set.contains(pkg.node_id) &&
                            !implied_set.contains(pkg.node_id))
                            continue;

                        if (!search_query.empty())
                        {
                            bool matches =
                                contains_case_insensitive(pkg.node_id, search_query) ||
                                contains_case_insensitive(pkg.name, search_query);
                            for (const auto &title : pkg.menu_path)
                                matches = matches ||
                                          contains_case_insensitive(title, search_query);
                            if (!matches)
                                continue;
                        }

                        menu_entries[book_index].push_back({nullptr, package_index, false});
                        const std::string path = package_path(pkg);
                        const std::string display_title =
                            path.empty() ? package_title(pkg) : path + " / " + package_title(pkg);
                        display_labels[book_index].push_back(
                            package_marker(pkg) + display_title);
                    }
                }
                if (selected_indexes[book_index] >= static_cast<int>(display_labels[book_index].size()))
                {
                    selected_indexes[book_index] = std::max(
                        0, static_cast<int>(display_labels[book_index].size()) - 1);
                }
            }
        };
        rebuild_lists();

        /// @brief Moves one book's package browser to its parent and restores the exited folder selection.
        ///
        /// @param book_index Index of the book whose folder stack is being changed.
        /// @return None.
        /// @throws None.
        auto navigate_up = [&](size_t book_index)
        {
            if (navigation_stacks[book_index].empty())
                return;

            const PackageMenuNode *previous_folder = navigation_stacks[book_index].back();
            navigation_stacks[book_index].pop_back();
            rebuild_lists();
            const auto folder = std::find_if(
                menu_entries[book_index].begin(), menu_entries[book_index].end(),
                [previous_folder](const MenuEntry &entry)
                {
                    return entry.is_submenu && entry.submenu == previous_folder;
                });
            if (folder != menu_entries[book_index].end())
            {
                selected_indexes[book_index] = static_cast<int>(
                    std::distance(menu_entries[book_index].begin(), folder));
            }
        };

        /// @brief Opens the highlighted folder and starts its menu at the parent entry.
        ///
        /// @param book_index Index of the book whose highlighted folder is being opened.
        /// @return True when a folder was opened; otherwise false.
        /// @throws None.
        auto open_selected_folder = [&](size_t book_index)
        {
            const int selected_index = selected_indexes[book_index];
            if (selected_index < 0 ||
                selected_index >= static_cast<int>(menu_entries[book_index].size()))
                return false;

            const MenuEntry &entry =
                menu_entries[book_index][static_cast<size_t>(selected_index)];
            if (!entry.is_submenu)
                return false;

            navigation_stacks[book_index].push_back(entry.submenu);
            selected_indexes[book_index] = 0;
            rebuild_lists();
            return true;
        };

        /// @brief Describes the current package-list mode or hierarchical folder path.
        ///
        /// @param book_index Index of the active book.
        /// @return Search, selected-only, or current-folder breadcrumb text.
        /// @throws None.
        auto package_breadcrumb = [&](size_t book_index)
        {
            if (show_selected_only && !search_query.empty())
                return std::string("[SELECTED ONLY] Search results");
            if (show_selected_only)
                return std::string("[SELECTED ONLY]");
            if (!search_query.empty())
                return std::string("Search results");
            if (navigation_stacks[book_index].empty())
                return std::string("Browse by part and chapter");

            std::string breadcrumb;
            for (const auto *node : navigation_stacks[book_index])
            {
                if (!breadcrumb.empty())
                    breadcrumb += " / ";
                breadcrumb += node->title;
            }
            return breadcrumb;
        };

        InputOption search_opt;
        search_opt.transform = mc_input_option().transform;
        search_opt.on_change = [&]
        {
            for (auto &stack : navigation_stacks)
                stack.clear();
            browser.set_search_query(search_query);
            rebuild_lists();
        };
        auto search_box = Input(&search_query, "Filter packages in all books...", search_opt);

        Components package_pages;
        for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
        {
            MenuOption menu_opt;
            menu_opt.entries_option.transform = mc_menu_entry;
            menu_opt.on_enter = [&, book_index]
            {
                const int selected_index = selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(menu_entries[book_index].size()))
                    return;

                const MenuEntry entry = menu_entries[book_index][static_cast<size_t>(selected_index)];
                if (entry.is_back)
                {
                    navigate_up(book_index);
                    return;
                }
                else if (entry.is_submenu)
                {
                    open_selected_folder(book_index);
                    return;
                }
                else
                {
                    const auto &pkg = available_packages[entry.package_index];
                    if (pkg.book == core::BookSource::LFS ||
                        pkg.book == core::BookSource::MLFS)
                        return;
                    if (selected_set.contains(pkg.node_id))
                        selected_set.erase(pkg.node_id);
                    else
                        selected_set.insert(pkg.node_id);
                    browser.toggle_package(pkg);
                }
                rebuild_lists();
            };
            auto pkg_menu = Menu(&display_labels[book_index], &selected_indexes[book_index], menu_opt);
            auto pkg_menu_events = CatchEvent(pkg_menu, [&, book_index](Event event)
            {
                if (event != Event::Character(' '))
                    return false;
                const int selected_index = selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(menu_entries[book_index].size()))
                    return true;
                const MenuEntry entry =
                    menu_entries[book_index][static_cast<size_t>(selected_index)];
                if (entry.is_back || entry.is_submenu)
                    return true;
                const auto &pkg = available_packages[entry.package_index];
                if (pkg.book != core::BookSource::LFS &&
                    pkg.book != core::BookSource::MLFS)
                {
                    if (selected_set.contains(pkg.node_id))
                        selected_set.erase(pkg.node_id);
                    else
                        selected_set.insert(pkg.node_id);
                    browser.toggle_package(pkg);
                    rebuild_lists();
                }
                return true;
            });
            auto page_content = Container::Vertical({pkg_menu_events});
            /// @brief Renders one book's package list and its optional package inspector pane.
            ///
            /// @return The package browser view for the captured book.
            /// @throws None.
            package_pages.push_back(Renderer(page_content, [&, book_index, pkg_menu_events]
                                             {
                const std::string breadcrumb = package_breadcrumb(book_index);
                Element list_content;
                if (display_labels[book_index].empty())
                {
                    const std::string empty_message =
                        show_selected_only && search_query.empty()
                            ? "No selected or implied packages in this book."
                            : search_query.empty() && !show_selected_only
                                  ? "No packages in this section."
                                  : "No packages match the search.";
                    list_content = vbox({
                        text(empty_message),
                        text("Use the book structure or search to find packages.") | dim});
                }
                else
                {
                    list_content = pkg_menu_events->Render() |
                                   vscroll_indicator | frame | flex |
                                   kMcPanelBackground;
                }

                Element left_pane = vbox({
                    text(breadcrumb) | color(Color::Yellow) | bold,
                    separator() | color(kMcBorder) | bgcolor(kMcBlue),
                    list_content | flex}) |
                    flex_grow_factor(show_info_pane ? 3 : 1) | flex_shrink |
                    kMcPanelBackground;
                if (!show_info_pane)
                    return left_pane | flex | kMcPanelBackground;

                Elements inspector_lines;
                const int selected_index = selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(menu_entries[book_index].size()))
                {
                    inspector_lines.push_back(
                        text("Select a folder or package to inspect.") | dim);
                }
                else
                {
                    const MenuEntry &entry =
                        menu_entries[book_index][static_cast<size_t>(selected_index)];
                    if (entry.is_back)
                    {
                        inspector_lines.push_back(text("Back to parent") |
                                                  color(Color::Yellow) | bold);
                        inspector_lines.push_back(paragraph(
                            "Current path: " + breadcrumb));
                        inspector_lines.push_back(
                            paragraph("Press Enter, Backspace, or Left to return to the parent."));
                    }
                    else if (entry.is_submenu)
                    {
                        size_t subfolder_count = 0;
                        size_t package_count = 0;
                        std::vector<const PackageMenuNode *> pending = {entry.submenu};
                        while (!pending.empty())
                        {
                            const PackageMenuNode *folder = pending.back();
                            pending.pop_back();
                            package_count += folder->package_indexes.size();
                            subfolder_count += folder->children.size();
                            for (const auto &child : folder->children)
                                pending.push_back(&child);
                        }
                        inspector_lines.push_back(
                            text(entry.submenu->title) | color(Color::Yellow) | bold);
                        inspector_lines.push_back(text(
                            "Subfolders: " + std::to_string(subfolder_count)));
                        inspector_lines.push_back(text(
                            "Buildable packages: " + std::to_string(package_count)));
                        inspector_lines.push_back(
                            paragraph("Press Enter or Right to open this folder."));
                    }
                    else
                    {
                        const auto &pkg = available_packages[entry.package_index];
                        inspector_lines.push_back(
                            paragraph(package_title(pkg)) | color(Color::Yellow) | bold);
                        inspector_lines.push_back(paragraph("ID: " + pkg.node_id));
                        switch (pkg.context)
                        {
                        case core::ExecContext::HostCrossUser:
                            inspector_lines.push_back(text("Context: HostCrossUser"));
                            break;
                        case core::ExecContext::ChrootRoot:
                            inspector_lines.push_back(text("Context: ChrootRoot"));
                            break;
                        case core::ExecContext::ChrootUnprivileged:
                            inspector_lines.push_back(text("Context: ChrootUnprivileged"));
                            break;
                        }

                        if (pkg.book == core::BookSource::LFS ||
                            pkg.book == core::BookSource::MLFS)
                        {
                            inspector_lines.push_back(
                                text("[BASE] Included by profile") | bold);
                        }
                        else if (selected_set.contains(pkg.node_id))
                        {
                            inspector_lines.push_back(
                                text("[X] Explicitly selected") |
                                color(Color::Yellow) | bold);
                        }
                        else if (implied_set.contains(pkg.node_id))
                        {
                            std::vector<std::string> parents;
                            const auto requiring = required_by.find(pkg.node_id);
                            if (requiring != required_by.end())
                            {
                                parents.assign(
                                    requiring->second.begin(), requiring->second.end());
                                std::sort(parents.begin(), parents.end());
                            }
                            std::string parent_list;
                            for (const auto &parent : parents)
                            {
                                if (!parent_list.empty())
                                    parent_list += ", ";
                                parent_list += parent;
                            }
                            inspector_lines.push_back(paragraph(
                                "[DEP] Pulled in by: " +
                                (parent_list.empty() ? std::string("dependency closure")
                                                     : parent_list)) |
                                color(Color::CyanLight) | bold);
                        }
                        else
                        {
                            inspector_lines.push_back(text("Not selected") | dim);
                        }

                        /// @brief Adds a labeled direct-dependency group to the inspector.
                        ///
                        /// @param title Group heading.
                        /// @param dependencies Direct dependency references to display.
                        /// @return None.
                        /// @throws None.
                        auto append_dependency_group =
                            [&](std::string_view title,
                                const std::vector<std::string> &dependencies)
                        {
                            inspector_lines.push_back(
                                text(std::string(title) + ":") | bold);
                            if (dependencies.empty())
                            {
                                inspector_lines.push_back(text("  (none)") | dim);
                                return;
                            }
                            for (const auto &dependency : dependencies)
                                inspector_lines.push_back(
                                    paragraph("  - " + dependency));
                        };
                        append_dependency_group("Required", pkg.dependencies.required);
                        append_dependency_group("Recommended", pkg.dependencies.recommended);
                        append_dependency_group("Optional", pkg.dependencies.optional);

                        inspector_lines.push_back(text("Sources and patches:") | bold);
                        if (pkg.artifacts.empty())
                        {
                            inspector_lines.push_back(text("  (none)") | dim);
                        }
                        else
                        {
                            for (const auto &artifact : pkg.artifacts)
                            {
                                inspector_lines.push_back(paragraph(
                                    std::string(artifact.is_patch ? "  Patch: "
                                                                  : "  Source: ") +
                                    artifact.filename));
                            }
                        }
                    }
                }

                Element info_pane = vbox({
                    text("PACKAGE INSPECTOR") | color(Color::Yellow) | bold,
                    separator() | color(kMcBorder) | bgcolor(kMcBlue),
                    vbox(std::move(inspector_lines)) | vscroll_indicator | frame | flex}) |
                    borderStyled(LIGHT, kMcBorder) |
                    flex_grow_factor(2) | flex_shrink | kMcPanelBackground;
                return hbox({left_pane, info_pane}) | flex | kMcPanelBackground; }));
        }

        int focused_book = active_book;
        MenuOption book_tab_option = MenuOption::Horizontal();
        book_tab_option.entries_option.transform = [&](const EntryState &state)
        {
            EntryState tab_state = state;
            tab_state.active = state.index == active_book;
            return mc_book_tab(tab_state);
        };
        book_tab_option.on_enter = [&] { active_book = focused_book; };
        auto book_navigation = Menu(
            &book_tab_labels, &focused_book, book_tab_option);
        auto package_tabs = Container::Tab(std::move(package_pages), &active_book);

        int active_main_page = 0;
        int active_settings_page = 0;
        int selected_settings_index = 0;
        const std::vector<std::string> settings_labels = {
            "Distribution  --->",
            "System & Locale (Ch. 8-9)  --->",
            "Kernel & Storage (Ch. 10)  --->",
            "Build  --->",
            "Dependencies  --->"};
        MenuOption settings_menu_opt;
        settings_menu_opt.entries_option.transform = mc_menu_entry;
        settings_menu_opt.on_enter = [&]
        {
            if (selected_settings_index < 0 ||
                selected_settings_index >= static_cast<int>(settings_labels.size()))
                return;
            active_settings_page = selected_settings_index;
            active_main_page = 1;
        };
        auto settings_menu = Menu(
            &settings_labels, &selected_settings_index, settings_menu_opt);

        auto hostname_input = Input(&hostname, "hostname", mc_input_option());
        auto timezone_input = Input(&timezone, "Region/City", mc_input_option());
        auto locale_input = Input(&locale, "C.UTF-8", mc_input_option());
        auto keymap_input = Input(&keymap, "us", mc_input_option());
        auto paper_size_input = Input(&paper_size, "A4 or letter", mc_input_option());
        auto kernel_config_input = Input(
            &kernel_config, "/path/to/.config", mc_input_option());
        auto root_device_input = Input(&root_device, "/dev/sda2", mc_input_option());
        auto root_fstype_input = Input(&root_fstype, "ext4", mc_input_option());
        auto recommended_option = mc_checkbox_option();
        /// @brief Rebuilds package rows after the recommendation setting changes.
        ///
        /// @return None.
        /// @throws None.
        recommended_option.on_change = [&] {
            browser.set_include_recommended(config.include_recommended);
            rebuild_lists();
        };
        auto toggle_rec = Checkbox(
            "Include Recommended Dependencies", &config.include_recommended,
            recommended_option);
        auto optional_option = mc_checkbox_option();
        /// @brief Rebuilds package rows after the optional-dependency setting changes.
        ///
        /// @return None.
        /// @throws None.
        optional_option.on_change = [&] {
            browser.set_include_optional(config.include_optional);
            rebuild_lists();
        };
        auto toggle_opt = Checkbox(
            "Include Optional Dependencies", &config.include_optional,
            optional_option);
        auto toggle_tests = Checkbox(
            "Run package test suites", &config.run_tests, mc_checkbox_option());

        auto render_input_row = [](std::string_view label, const Component &input)
        {
            using namespace ftxui;
            const bool focused = input->Focused();
            Element label_element = text(" " + std::string(label) + " ") |
                                   color(focused ? Color::Black : Color::White) |
                                   bgcolor(focused ? kMcCyan : kMcBlue);
            Element input_element = input->Render() |
                                    color(focused ? Color::Yellow : Color::CyanLight) |
                                    bgcolor(focused ? kMcBlue : kMcInputRecessed);
            if (focused)
            {
                label_element |= bold;
                input_element |= bold;
            }
            return hbox({label_element, input_element | flex}) | xflex;
        };

        std::array<std::vector<std::string>, 5> settings_back_labels;
        for (auto &labels : settings_back_labels)
            labels.push_back("[..] Back to package menu");
        std::array<int, 5> settings_back_indexes = {};
        /// @brief Creates a settings-page menu entry that returns focus to the settings selector.
        ///
        /// @param page_index Index of the settings page owning the back entry.
        /// @return A menu component for returning to the package browser.
        /// @throws None.
        auto make_settings_back_menu = [&](size_t page_index)
        {
            MenuOption back_opt;
            back_opt.entries_option.transform = mc_menu_entry;
            back_opt.on_enter = [&]
            {
                active_main_page = 0;
                settings_menu->TakeFocus();
            };
            return Menu(
                &settings_back_labels[page_index],
                &settings_back_indexes[page_index],
                back_opt);
        };
        Components settings_back_menus;
        for (size_t page_index = 0; page_index < settings_back_labels.size(); ++page_index)
            settings_back_menus.push_back(make_settings_back_menu(page_index));

        auto distribution_page_content = Container::Vertical({
            settings_back_menus[0],
            profile_selector,
            name_input,
            architecture_input,
            init_system_selector});
        auto distribution_page = Renderer(distribution_page_content, [&]
                                          {
            return vbox({
                       text("Settings / Distribution") | color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       settings_back_menus[0]->Render(),
                       text("Base profile"),
                       profile_selector->Render(),
                       render_input_row("Distribution name:", name_input),
                       render_input_row("Target architecture:", architecture_input),
                       text("Init system"),
                       init_system_selector->Render(),
                       text("The selected profile automatically includes its ordered LFS or MLFS base; MLFS uses the multilib branch.") | dim}) |
                   flex | kMcPanelBackground | kMcFrame; });

        auto system_page_content = Container::Vertical({
            settings_back_menus[1],
            hostname_input,
            timezone_input,
            locale_input,
            keymap_input,
            paper_size_input});
        auto system_page = Renderer(system_page_content, [&]
                                    {
            return vbox({
                       text("Settings / System & Locale (Chapters 8-9)") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       settings_back_menus[1]->Render(),
                       render_input_row("Hostname:", hostname_input),
                       render_input_row("Timezone:", timezone_input),
                       render_input_row("Locale:", locale_input),
                       render_input_row("Console keymap:", keymap_input),
                       render_input_row("Paper size:", paper_size_input),
                       text("Paper size must be A4 or letter.") | dim}) |
                   flex | kMcPanelBackground | kMcFrame; });

        auto kernel_page_content = Container::Vertical({
            settings_back_menus[2],
            kernel_config_input,
            root_device_input,
            root_fstype_input});
        auto kernel_page = Renderer(kernel_page_content, [&]
                                    {
            std::string kernel_status;
            bool kernel_config_valid = false;
            if (kernel_config.empty())
            {
                kernel_status = "No kernel .config specified; make defconfig will be used.";
            }
            else
            {
                std::error_code ec;
                kernel_config_valid =
                    std::filesystem::is_regular_file(kernel_config, ec) && !ec;
                if (kernel_config_valid)
                    kernel_status = "Kernel config file exists.";
                else
                    kernel_status = "Warning: kernel config file does not exist or is not a regular file.";
            }
            return vbox({
                       text("Settings / Kernel & Storage (Chapter 10)") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       settings_back_menus[2]->Render(),
                       render_input_row("Kernel .config path:", kernel_config_input),
                       text(kernel_status) |
                           (kernel_config.empty() || kernel_config_valid
                                ? color(Color::Green)
                                : color(Color::Red)),
                       render_input_row("Root device:", root_device_input),
                       render_input_row("Root filesystem type:", root_fstype_input)}) |
                   flex | kMcPanelBackground | kMcFrame; });

        auto build_page_content = Container::Vertical({
            settings_back_menus[3],
            jobs_input,
            toggle_tests});
        auto build_page = Renderer(build_page_content, [&]
                                   {
            return vbox({
                       text("Settings / Build") | color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       settings_back_menus[3]->Render(),
                       render_input_row("Parallel jobs:", jobs_input),
                       toggle_tests->Render()}) |
                   flex | kMcPanelBackground | kMcFrame; });

        auto dependencies_page_content = Container::Vertical({
            settings_back_menus[4],
            toggle_rec,
            toggle_opt});
        auto dependencies_page = Renderer(dependencies_page_content, [&]
                                          {
            return vbox({
                       text("Settings / Dependencies") | color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       settings_back_menus[4]->Render(),
                       toggle_rec->Render(),
                       toggle_opt->Render()}) |
                   flex | kMcPanelBackground | kMcFrame; });
        auto settings_pages = Container::Tab(
            {distribution_page, system_page, kernel_page, build_page, dependencies_page},
            &active_settings_page);

        auto package_browser_content = Container::Vertical({
            search_box,
            package_tabs,
            settings_menu});
        auto package_browser = Renderer(package_browser_content, [&]
                                        {
            return vbox({
                       render_input_row("Search:", search_box),
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       text("Book: " + book_names[static_cast<size_t>(active_book)]) |
                           color(Color::Yellow) | bold,
                       package_tabs->Render() | flex | kMcPanelBackground,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       text("Settings") | color(Color::Yellow) | bold,
                       settings_menu->Render()}) |
                   flex | kMcPanelBackground | kMcFrame; });
        auto main_pages = Container::Tab(
            {package_browser, settings_pages},
            &active_main_page);

        const Components text_inputs = {
            search_box, name_input, architecture_input, jobs_input,
            hostname_input, timezone_input, locale_input, keymap_input,
            paper_size_input, kernel_config_input, root_device_input,
            root_fstype_input};
        auto text_input_focused = [&]
        {
            return std::any_of(
                text_inputs.begin(), text_inputs.end(),
                [](const Component &input) { return input->Focused(); });
        };

        auto save_configuration = [&]
        {
            if (paper_size != "A4" && paper_size != "letter")
            {
                config_error = "Paper size must be either A4 or letter.";
                return false;
            }
            int jobs = 0;
            const auto parsed_jobs = std::from_chars(
                jobs_text.data(), jobs_text.data() + jobs_text.size(), jobs);
            if (parsed_jobs.ec != std::errc{} ||
                parsed_jobs.ptr != jobs_text.data() + jobs_text.size() ||
                jobs < 1)
            {
                config_error = "Jobs must be a positive whole number.";
                return false;
            }
            config.name = distro_name;
            config.target_arch = target_arch;
            config.jobs = jobs;
            config.hostname = hostname;
            config.timezone = timezone;
            config.locale = locale;
            config.keymap = keymap;
            config.paper_size = paper_size;
            config.kernel_config = kernel_config;
            config.root_device = root_device;
            config.root_fstype = root_fstype;
            config.init_system = init_systems[static_cast<size_t>(selected_init_system)];
            config.profile = profiles[static_cast<size_t>(selected_profile)];
            config.selected_packages.assign(
                browser.selected_set.begin(), browser.selected_set.end());
            std::sort(config.selected_packages.begin(), config.selected_packages.end());
            config_error.clear();
            saved = true;
            return true;
        };
        auto save_and_exit = [&]
        {
            if (save_configuration())
                screen.ExitLoopClosure()();
        };
        auto cancel_and_exit = [&]
        {
            saved = false;
            screen.ExitLoopClosure()();
        };

        auto btn_save = Button(
            "Save & Exit [F10]", save_and_exit, mc_action_button_option());

        auto btn_quit = Button(
            "Cancel [Esc]", cancel_and_exit, mc_action_button_option());

        auto layout = Container::Vertical({
            book_navigation,
            main_pages,
            Container::Horizontal({btn_save, btn_quit})});

        auto renderer = Renderer(layout, [&]
                                 {
            Element header = hbox({
                text(" ALFS-NEXT ") |
                    bgcolor(kMcCyan) | color(Color::Black) | bold,
                book_navigation->Render(),
                filler()}) |
                bgcolor(kMcCyan) | xflex;
            Element error_banner = config_error.empty()
                ? text("")
                : hbox({text(" " + config_error + " "), filler()}) |
                      bgcolor(Color::Red) | color(Color::White) | bold | xflex;
            return vbox({
                       header,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       error_banner,
                       main_pages->Render() | flex | kMcPanelBackground,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       hbox({btn_save->Render(),
                             text("  "),
                             btn_quit->Render(),
                             filler(),
                             text("Profile: " + profiles[static_cast<size_t>(selected_profile)] +
                                  "  |  Selected: " + std::to_string(selected_set.size()) +
                                  " packages  ")}) |
                           kMcPanelBackground | xflex,
                       hbox({text(" 1-5 Books  / Search  Space Toggle  s/F6 Selected  i/F9 Info  Bksp Up  F10 Save "),
                             filler()}) |
                           color(Color::White) | kMcPanelBackground | xflex}) |
                   flex | color(Color::White) | kMcPanelBackground | kMcFrame; });

        /// @brief Handles global configurator shortcuts before forwarding other events.
        ///
        /// @param event Keyboard or terminal event received by the configurator.
        /// @return True when the event is consumed by a global shortcut.
        /// @throws None.
        auto interactive = CatchEvent(renderer, [&](Event event)
                                      {
            if (event == Event::F10)
            {
                save_and_exit();
                return true;
            }
            if (active_main_page == 1)
            {
                if ((event == Event::Escape || event == Event::Backspace) &&
                    !text_input_focused())
                {
                    active_main_page = 0;
                    settings_menu->TakeFocus();
                    return true;
                }
                if (event == Event::Escape || event == Event::Backspace)
                    return false;
            }
            if (active_main_page == 0 && search_box->Focused() &&
                (event == Event::ArrowDown || event == Event::Return))
            {
                selected_indexes[static_cast<size_t>(active_book)] = 0;
                package_tabs->TakeFocus();
                return true;
            }
            if (event == Event::Escape)
            {
                if (!search_query.empty())
                {
                    search_query.clear();
                    browser.clear_search();
                    for (auto &stack : navigation_stacks)
                        stack.clear();
                    rebuild_lists();
                }
                else if (show_selected_only)
                {
                    show_selected_only = false;
                    rebuild_lists();
                }
                else if (!navigation_stacks[static_cast<size_t>(active_book)].empty())
                    navigate_up(static_cast<size_t>(active_book));
                else
                    cancel_and_exit();
                return true;
            }
            if (active_main_page == 0 && !text_input_focused() &&
                event == Event::Backspace && !search_query.empty())
            {
                search_query.clear();
                browser.clear_search();
                for (auto &stack : navigation_stacks)
                    stack.clear();
                rebuild_lists();
                return true;
            }
            if (event == Event::Backspace && !text_input_focused() &&
                active_main_page == 0 && search_query.empty() &&
                !navigation_stacks[static_cast<size_t>(active_book)].empty())
            {
                navigate_up(static_cast<size_t>(active_book));
                return true;
            }
            if (event == Event::Backspace && !text_input_focused() &&
                active_main_page == 0 && search_query.empty() &&
                navigation_stacks[static_cast<size_t>(active_book)].empty() &&
                show_selected_only)
            {
                show_selected_only = false;
                rebuild_lists();
                return true;
            }

            int requested_book = -1;
            if (event == Event::F1) requested_book = 0;
            else if (event == Event::F2) requested_book = 1;
            else if (event == Event::F3) requested_book = 2;
            else if (event == Event::F4) requested_book = 3;
            else if (event == Event::F5) requested_book = 4;
            else if (!text_input_focused())
            {
                if (event == Event::Character('1')) requested_book = 0;
                else if (event == Event::Character('2')) requested_book = 1;
                else if (event == Event::Character('3')) requested_book = 2;
                else if (event == Event::Character('4')) requested_book = 3;
                else if (event == Event::Character('5')) requested_book = 4;
            }

            if (requested_book >= 0)
            {
                active_book = requested_book;
                focused_book = requested_book;
                active_main_page = 0;
                book_navigation->TakeFocus();
                return true;
            }
            if (event == Event::Character('/') && !text_input_focused())
            {
                active_main_page = 0;
                search_box->TakeFocus();
                return true;
            }
            if (active_main_page == 0)
            {
                if (event == Event::F6 ||
                    (event == Event::Character('s') && !text_input_focused()))
                {
                    show_selected_only = !show_selected_only;
                    rebuild_lists();
                    return true;
                }
                if (event == Event::F9 ||
                    (event == Event::Character('i') && !text_input_focused()))
                {
                    show_info_pane = !show_info_pane;
                    return true;
                }
            }
            if (!text_input_focused() && active_main_page == 0 &&
                search_query.empty() && package_tabs->Focused())
            {
                if (event == Event::ArrowLeft &&
                    !navigation_stacks[static_cast<size_t>(active_book)].empty())
                {
                    navigate_up(static_cast<size_t>(active_book));
                    return true;
                }
                if (event == Event::ArrowRight &&
                    open_selected_folder(static_cast<size_t>(active_book)))
                    return true;
            }
            return false;
        });

        screen.Loop(interactive);
        return saved;
    }
} // namespace alfs::tui
