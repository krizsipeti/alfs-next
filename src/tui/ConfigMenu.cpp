#include "alfs/tui/ConfigMenu.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <algorithm>
#include <array>
#include <unordered_set>

namespace alfs::tui
{
    bool ConfigMenu::run(
        core::DistroConfig &config,
        const std::vector<core::PackageNode> &available_packages)
    {
        using namespace ftxui;
        auto screen = ScreenInteractive::Fullscreen();
        bool saved = false;
        std::unordered_set<std::string> selected_set(
            config.selected_packages.begin(),
            config.selected_packages.end());
        std::string search_query;
        const std::array<core::BookSource, 4> book_sources = {
            core::BookSource::LFS,
            core::BookSource::BLFS,
            core::BookSource::GLFS,
            core::BookSource::SLFS};
        const std::array<std::string, 4> book_names = {"LFS", "BLFS", "GLFS", "SLFS"};
        std::array<std::vector<std::string>, 4> filtered_ids;
        std::array<std::vector<std::string>, 4> display_labels;
        std::array<int, 4> selected_indexes = {};
        int active_book = 0;

        auto rebuild_lists = [&]
        {
            for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
            {
                filtered_ids[book_index].clear();
                display_labels[book_index].clear();
            }
            for (const auto &pkg : available_packages)
            {
                for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
                {
                    if (pkg.book != book_sources[book_index])
                    {
                        continue;
                    }
                    if (search_query.empty() ||
                        pkg.node_id.find(search_query) != std::string::npos ||
                        pkg.name.find(search_query) != std::string::npos)
                    {
                        filtered_ids[book_index].push_back(pkg.node_id);
                        bool checked = selected_set.find(pkg.node_id) != selected_set.end();
                        display_labels[book_index].push_back(
                            (checked ? "[X] " : "[ ] ") + pkg.node_id + " (" + pkg.name + ")");
                    }
                }
            }
            for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
            {
                if (selected_indexes[book_index] >= static_cast<int>(display_labels[book_index].size()))
                {
                    selected_indexes[book_index] = std::max(
                        0, static_cast<int>(display_labels[book_index].size()) - 1);
                }
            }
        };
        rebuild_lists();

        InputOption search_opt;
        search_opt.on_change = rebuild_lists;
        auto search_box = Input(&search_query, "Filter packages in all books...", search_opt);

        Components package_pages;
        for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
        {
            MenuOption menu_opt;
            menu_opt.on_enter = [&, book_index]
            {
                const int selected_index = selected_indexes[book_index];
                if (selected_index >= 0 &&
                    selected_index < static_cast<int>(filtered_ids[book_index].size()))
                {
                    const auto &id = filtered_ids[book_index][static_cast<size_t>(selected_index)];
                    if (selected_set.find(id) != selected_set.end())
                    {
                        selected_set.erase(id);
                    }
                    else
                    {
                        selected_set.insert(id);
                    }
                    rebuild_lists();
                }
            };
            auto pkg_menu = Menu(&display_labels[book_index], &selected_indexes[book_index], menu_opt);
            package_pages.push_back(Renderer(pkg_menu, [&, book_index, pkg_menu]
                                             {
                if (display_labels[book_index].empty())
                {
                    return text(search_query.empty()
                                    ? "No packages available in this book."
                                    : "No packages match the search in this book.") | dim;
                }
                return pkg_menu->Render() | vscroll_indicator | frame | flex; }));
        }

        Components book_buttons;
        for (size_t book_index = 0; book_index < book_names.size(); ++book_index)
        {
            book_buttons.push_back(Button(book_names[book_index], [&, book_index]
                                          { active_book = static_cast<int>(book_index); }));
        }
        auto book_navigation = Container::Horizontal(std::move(book_buttons));
        auto package_tabs = Container::Tab(std::move(package_pages), &active_book);

        auto toggle_rec = Checkbox("Include Recommended Dependencies", &config.include_recommended);
        auto toggle_opt = Checkbox("Include Optional Dependencies", &config.include_optional);

        auto btn_save = Button("Save & Exit", [&]
                               {
        config.selected_packages.assign(selected_set.begin(), selected_set.end());
        std::sort(config.selected_packages.begin(), config.selected_packages.end());
        saved = true;
        screen.ExitLoopClosure()(); });

        auto btn_quit = Button("Cancel", [&]
                               {
        saved = false;
        screen.ExitLoopClosure()(); });

        auto layout = Container::Vertical({search_box,
                                           book_navigation,
                                           package_tabs,
                                           toggle_rec,
                                           toggle_opt,
                                           Container::Horizontal({btn_save, btn_quit})});

        auto renderer = Renderer(layout, [&]
                                 { return vbox({text(" ALFS-NEXT :: Unified LFS / BLFS / GLFS / SLFS Configurator ") | bold | inverted,
                                                separator(),
                                                hbox({text(" Search: "), search_box->Render()}),
                                                separator(),
                                                hbox({text("Book: " + book_names[static_cast<size_t>(active_book)]) | bold,
                                                      text("  "),
                                                      book_navigation->Render()}),
                                                separator(),
                                                package_tabs->Render() | flex,
                                                separator(),
                                                hbox({toggle_rec->Render(), text("   "), toggle_opt->Render()}),
                                                separator(),
                                                hbox({btn_save->Render(),
                                                      text("  "),
                                                      btn_quit->Render(),
                                                      filler(),
                                                      text("Selected: " + std::to_string(selected_set.size()) + " packages  ")})}) |
                                          border; });

        screen.Loop(renderer);
        return saved;
    }
} // namespace alfs::tui
