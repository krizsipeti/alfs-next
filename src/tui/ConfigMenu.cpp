#include "alfs/tui/ConfigMenu.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <iterator>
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
        auto profile_selector = Radiobox(profile_labels, &selected_profile);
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
        const std::array<core::BookSource, 5> book_sources = {
            core::BookSource::LFS,
            core::BookSource::MLFS,
            core::BookSource::BLFS,
            core::BookSource::GLFS,
            core::BookSource::SLFS};
        const std::array<std::string, 5> book_names = {"LFS", "MLFS", "BLFS", "GLFS", "SLFS"};
        std::array<PackageMenuNode, 5> package_trees;
        std::array<std::vector<const PackageMenuNode *>, 5> navigation_stacks;
        std::array<std::vector<MenuEntry>, 5> menu_entries;
        std::array<std::vector<std::string>, 5> display_labels;
        std::array<int, 5> selected_indexes = {};
        int active_book = 0;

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

        auto rebuild_lists = [&]
        {
            for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
            {
                menu_entries[book_index].clear();
                display_labels[book_index].clear();

                if (search_query.empty())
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
                        const bool base_node =
                            pkg.book == core::BookSource::LFS || pkg.book == core::BookSource::MLFS;
                        const bool checked = selected_set.find(pkg.node_id) != selected_set.end();
                        const std::string marker = base_node ? "[BASE] " : (checked ? "[X] " : "[ ] ");
                        display_labels[book_index].push_back(marker + package_title(pkg));
                    }
                }
                else
                {
                    for (size_t package_index = 0; package_index < available_packages.size(); ++package_index)
                    {
                        const auto &pkg = available_packages[package_index];
                        if (!pkg.buildable || pkg.book != book_sources[book_index])
                            continue;

                        bool matches = pkg.node_id.find(search_query) != std::string::npos ||
                                       pkg.name.find(search_query) != std::string::npos;
                        for (const auto &title : pkg.menu_path)
                            matches = matches || title.find(search_query) != std::string::npos;
                        if (!matches)
                            continue;

                        menu_entries[book_index].push_back({nullptr, package_index, false});
                        std::string path;
                        for (const auto &title : pkg.menu_path)
                        {
                            if (!path.empty())
                                path += " / ";
                            path += title;
                        }
                        const std::string display_title =
                            path.empty() ? package_title(pkg) : path + " / " + package_title(pkg);
                        const bool base_node =
                            pkg.book == core::BookSource::LFS || pkg.book == core::BookSource::MLFS;
                        const bool checked = selected_set.find(pkg.node_id) != selected_set.end();
                        const std::string marker = base_node ? "[BASE] " : (checked ? "[X] " : "[ ] ");
                        display_labels[book_index].push_back(marker + display_title);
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

        InputOption search_opt;
        search_opt.on_change = [&]
        {
            for (auto &stack : navigation_stacks)
                stack.clear();
            rebuild_lists();
        };
        auto search_box = Input(&search_query, "Filter packages in all books...", search_opt);

        Components package_pages;
        for (size_t book_index = 0; book_index < book_sources.size(); ++book_index)
        {
            MenuOption menu_opt;
            menu_opt.on_enter = [&, book_index]
            {
                const int selected_index = selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(menu_entries[book_index].size()))
                    return;

                const MenuEntry entry = menu_entries[book_index][static_cast<size_t>(selected_index)];
                if (entry.is_back)
                {
                    navigation_stacks[book_index].pop_back();
                }
                else if (entry.is_submenu)
                {
                    navigation_stacks[book_index].push_back(entry.submenu);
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
                }
                rebuild_lists();
            };
            auto pkg_menu = Menu(&display_labels[book_index], &selected_indexes[book_index], menu_opt);
            auto page_content = Container::Vertical({pkg_menu});
            package_pages.push_back(Renderer(page_content, [&, book_index, pkg_menu]
                                             {
                std::string breadcrumb = "Browse by part and chapter";
                if (search_query.empty() && !navigation_stacks[book_index].empty())
                {
                    breadcrumb.clear();
                    for (const auto *node : navigation_stacks[book_index])
                    {
                        if (!breadcrumb.empty())
                            breadcrumb += " / ";
                        breadcrumb += node->title;
                    }
                }
                else if (!search_query.empty())
                {
                    breadcrumb = "Search results";
                }
                if (display_labels[book_index].empty())
                {
                    return vbox({
                               text(breadcrumb) | bold,
                               separator(),
                               text(search_query.empty() ? "No packages in this section."
                                                        : "No packages match the search."),
                               text("Use the book structure or search to find packages.") | dim}) |
                           flex;
                }
                return vbox({
                           text(breadcrumb) | bold,
                           separator(),
                           pkg_menu->Render() | vscroll_indicator | frame | flex}) |
                       flex; }));
        }

        Components book_buttons;
        for (size_t book_index = 0; book_index < book_names.size(); ++book_index)
        {
            book_buttons.push_back(Button(book_names[book_index], [&, book_index]
                                          { active_book = static_cast<int>(book_index); }));
        }
        auto book_navigation = Container::Horizontal(std::move(book_buttons));
        auto package_tabs = Container::Tab(std::move(package_pages), &active_book);

        int active_main_page = 0;
        int active_settings_page = 0;
        int selected_settings_index = 0;
        const std::vector<std::string> settings_labels = {
            "Distribution settings  --->",
            "Build settings  --->",
            "Dependencies  --->"};
        MenuOption settings_menu_opt;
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

        auto toggle_rec = Checkbox("Include Recommended Dependencies", &config.include_recommended);
        auto toggle_opt = Checkbox("Include Optional Dependencies", &config.include_optional);
        auto toggle_tests = Checkbox("Run package test suites", &config.run_tests);

        std::array<std::vector<std::string>, 3> settings_back_labels = {{
            {"[..] Back to package menu"},
            {"[..] Back to package menu"},
            {"[..] Back to package menu"}}};
        std::array<int, 3> settings_back_indexes = {};
        auto make_settings_back_menu = [&](size_t page_index)
        {
            MenuOption back_opt;
            back_opt.on_enter = [&] { active_main_page = 0; };
            return Menu(
                &settings_back_labels[page_index],
                &settings_back_indexes[page_index],
                back_opt);
        };
        auto distribution_back_menu = make_settings_back_menu(0);
        auto build_back_menu = make_settings_back_menu(1);
        auto dependencies_back_menu = make_settings_back_menu(2);

        auto distribution_page_content = Container::Vertical({
            distribution_back_menu,
            profile_selector,
            name_input,
            architecture_input,
            init_system_selector});
        auto distribution_page = Renderer(distribution_page_content, [&]
                                          {
            return vbox({
                       text("Settings / Distribution") | bold,
                       separator(),
                       distribution_back_menu->Render(),
                       text("Base profile"),
                       profile_selector->Render(),
                       hbox({text("Distribution name: "), name_input->Render() | flex}),
                       hbox({text("Target architecture: "), architecture_input->Render() | flex}),
                       text("Init system"),
                       init_system_selector->Render(),
                       text("The selected profile automatically includes its ordered LFS or MLFS base; MLFS uses the multilib branch.") | dim}) |
                   flex; });

        auto build_page_content = Container::Vertical({
            build_back_menu,
            jobs_input,
            toggle_tests});
        auto build_page = Renderer(build_page_content, [&]
                                   {
            return vbox({
                       text("Settings / Build") | bold,
                       separator(),
                       build_back_menu->Render(),
                       hbox({text("Parallel jobs: "), jobs_input->Render()}),
                       toggle_tests->Render()}) |
                   flex; });

        auto dependencies_page_content = Container::Vertical({
            dependencies_back_menu,
            toggle_rec,
            toggle_opt});
        auto dependencies_page = Renderer(dependencies_page_content, [&]
                                          {
            return vbox({
                       text("Settings / Dependencies") | bold,
                       separator(),
                       dependencies_back_menu->Render(),
                       toggle_rec->Render(),
                       toggle_opt->Render()}) |
                   flex; });
        auto settings_pages = Container::Tab(
            {distribution_page, build_page, dependencies_page},
            &active_settings_page);

        auto package_browser_content = Container::Vertical({
            search_box,
            book_navigation,
            package_tabs,
            settings_menu});
        auto package_browser = Renderer(package_browser_content, [&]
                                        {
            return vbox({
                       hbox({text(" Search: "), search_box->Render()}),
                       separator(),
                       hbox({text("Book: " + book_names[static_cast<size_t>(active_book)]) | bold,
                             text("  "),
                             book_navigation->Render()}),
                       separator(),
                       package_tabs->Render() | flex,
                       separator(),
                       text("Settings") | bold,
                       settings_menu->Render()}) |
                   flex; });
        auto main_pages = Container::Tab(
            {package_browser, settings_pages},
            &active_main_page);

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

        auto layout = Container::Vertical({
            main_pages,
            Container::Horizontal({btn_save, btn_quit})});

        auto renderer = Renderer(layout, [&]
                                 {
            return vbox({
                       text(" ALFS-NEXT :: Unified LFS / MLFS / BLFS / GLFS / SLFS Configurator ") | bold | inverted,
                       separator(),
                       config_error.empty() ? text("") : text(config_error) | color(Color::Red),
                       main_pages->Render() | flex,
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
