#include "alfs/tui/ConfigMenu.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <algorithm>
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
        std::vector<std::string> filtered_ids;
        std::vector<std::string> display_labels;
        int selected_index = 0;

        auto rebuild_list = [&]
        {
            filtered_ids.clear();
            display_labels.clear();
            for (const auto &pkg : available_packages)
            {
                if (search_query.empty() ||
                    pkg.node_id.find(search_query) != std::string::npos ||
                    pkg.name.find(search_query) != std::string::npos)
                {
                    filtered_ids.push_back(pkg.node_id);
                    bool checked = selected_set.find(pkg.node_id) != selected_set.end();
                    display_labels.push_back(
                        (checked ? "[X] " : "[ ] ") + pkg.node_id + " (" + pkg.name + ")");
                }
            }
            if (selected_index >= static_cast<int>(display_labels.size()))
            {
                selected_index = std::max(0, static_cast<int>(display_labels.size()) - 1);
            }
        };
        rebuild_list();

        InputOption search_opt;
        search_opt.on_change = rebuild_list;
        auto search_box = Input(&search_query, "Filter LFS/BLFS/GLFS packages...", search_opt);

        MenuOption menu_opt;
        menu_opt.on_enter = [&]
        {
            if (selected_index >= 0 && selected_index < static_cast<int>(filtered_ids.size()))
            {
                const auto &id = filtered_ids[static_cast<size_t>(selected_index)];
                if (selected_set.find(id) != selected_set.end())
                {
                    selected_set.erase(id);
                }
                else
                {
                    selected_set.insert(id);
                }
                rebuild_list();
            }
        };
        auto pkg_menu = Menu(&display_labels, &selected_index, menu_opt);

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
                                           pkg_menu,
                                           toggle_rec,
                                           toggle_opt,
                                           Container::Horizontal({btn_save, btn_quit})});

        auto renderer = Renderer(layout, [&]
                                 { return vbox({text(" ALFS-NEXT :: Unified LFS / BLFS / GLFS Configurator ") | bold | inverted,
                                                separator(),
                                                hbox({text(" Search: "), search_box->Render()}),
                                                separator(),
                                                pkg_menu->Render() | vscroll_indicator | frame | flex,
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
