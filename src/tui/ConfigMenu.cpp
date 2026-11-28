#include "alfs/tui/ConfigMenu.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <algorithm>
#include <array>
#include <charconv>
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
        std::string distro_name = config.name;
        std::string target_arch = config.target_arch;
        std::string jobs_text = std::to_string(config.jobs);
        std::string config_error;
        const std::array<std::string, 3> profiles = {"lfs", "mlfs", "glfs"};
        const std::array<std::string, 2> init_systems = {"systemd", "sysv"};
        int selected_profile = 0;
        int selected_init_system = config.init_system == "sysv" ? 1 : 0;
        if (config.profile == "mlfs")
            selected_profile = 1;
        else if (config.profile == "glfs")
            selected_profile = 2;
        auto profile_selector = Radiobox(
            std::vector<std::string>{"LFS", "MLFS (multilib)", "GLFS (MLFS base)"},
            &selected_profile);
        auto init_system_selector = Radiobox(
            std::vector<std::string>{"systemd", "sysv"}, &selected_init_system);
        auto name_input = Input(&distro_name, "Distribution name");
        auto architecture_input = Input(&target_arch, "Target architecture");
        auto jobs_input = Input(&jobs_text, "Jobs");

        std::unordered_set<std::string> selected_set;
        for (const auto &selected : config.selected_packages)
        {
            if (!selected.starts_with("lfs:") && !selected.starts_with("mlfs:"))
                selected_set.insert(selected);
        }
        std::string search_query;
        const std::array<core::BookSource, 5> book_sources = {
            core::BookSource::LFS,
            core::BookSource::MLFS,
            core::BookSource::BLFS,
            core::BookSource::GLFS,
            core::BookSource::SLFS};
        const std::array<std::string, 5> book_names = {"LFS", "MLFS", "BLFS", "GLFS", "SLFS"};
        std::array<std::vector<std::string>, 5> filtered_ids;
        std::array<std::vector<std::string>, 5> display_labels;
        std::array<int, 5> selected_indexes = {};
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
                if (!pkg.buildable)
                    continue;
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
                        const bool base_node =
                            pkg.book == core::BookSource::LFS || pkg.book == core::BookSource::MLFS;
                        const bool checked = selected_set.find(pkg.node_id) != selected_set.end();
                        const std::string marker = base_node ? "[BASE] " : (checked ? "[X] " : "[ ] ");
                        display_labels[book_index].push_back(marker + pkg.node_id + " (" + pkg.name + ")");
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
                if (book_sources[book_index] == core::BookSource::LFS ||
                    book_sources[book_index] == core::BookSource::MLFS)
                    return;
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
        auto toggle_tests = Checkbox("Run package test suites", &config.run_tests);

        auto btn_save = Button("Save & Exit", [&]
                               {
        int jobs = 0;
        const auto parsed_jobs = std::from_chars(
            jobs_text.data(), jobs_text.data() + jobs_text.size(), jobs);
        if (parsed_jobs.ec != std::errc{} ||
            parsed_jobs.ptr != jobs_text.data() + jobs_text.size() ||
            jobs < 1)
        {
            config_error = "Jobs must be a positive whole number.";
            return;
        }
        config.name = distro_name;
        config.target_arch = target_arch;
        config.jobs = jobs;
        config.init_system = init_systems[static_cast<size_t>(selected_init_system)];
        config.profile = profiles[static_cast<size_t>(selected_profile)];
        config.selected_packages.assign(selected_set.begin(), selected_set.end());
        std::sort(config.selected_packages.begin(), config.selected_packages.end());
        config_error.clear();
        saved = true;
        screen.ExitLoopClosure()(); });

        auto btn_quit = Button("Cancel", [&]
                               {
        saved = false;
        screen.ExitLoopClosure()(); });

        auto layout = Container::Vertical({search_box,
                                           profile_selector,
                                           init_system_selector,
                                           name_input,
                                           architecture_input,
                                           jobs_input,
                                           book_navigation,
                                           package_tabs,
                                           toggle_rec,
                                           toggle_opt,
                                           toggle_tests,
                                           Container::Horizontal({btn_save, btn_quit})});

        auto renderer = Renderer(layout, [&]
                                 { return vbox({                                 text(" ALFS-NEXT :: Unified LFS / MLFS / BLFS / GLFS / SLFS Configurator ") | bold | inverted,
                                                separator(),
                                                hbox({text("Base profile: "), profile_selector->Render()}),
                                                hbox({text("Distribution: "), name_input->Render() | flex,
                                                      text("  Architecture: "), architecture_input->Render() | flex,
                                                      text("  Jobs: "), jobs_input->Render()}),
                                                hbox({text("Init system: "), init_system_selector->Render()}),
                                                text("The selected profile automatically includes its ordered LFS or MLFS base; MLFS uses the multilib branch.") | dim,
                                                config_error.empty() ? text("") : text(config_error) | color(Color::Red),
                                                separator(),
                                                hbox({text(" Search: "), search_box->Render()}),
                                                separator(),
                                                hbox({text("Book: " + book_names[static_cast<size_t>(active_book)]) | bold,
                                                      text("  "),
                                                      book_navigation->Render()}),
                                                separator(),
                                                package_tabs->Render() | flex,
                                                separator(),
                                                hbox({toggle_rec->Render(), text("   "), toggle_opt->Render(),
                                                      text("   "), toggle_tests->Render()}),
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
