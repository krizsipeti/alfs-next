#include "alfs/tui/PackageBrowserState.hpp"

#include <cassert>
#include <iostream>
#include <vector>

/// @brief Verifies package browser tree, filtering, selection, and closure behavior.
///
/// @return Zero when all browser-state assertions pass.
/// @throws None.
int main()
{
    using namespace alfs::core;
    using namespace alfs::tui;

    PackageNode base;
    base.node_id = "lfs:gcc";
    base.xml_id = "gcc";
    base.name = "GCC";
    base.book = BookSource::LFS;
    base.buildable = true;
    base.estimated_sbu = 10.0;
    base.estimated_disk_mb = 1024.0;

    PackageNode app;
    app.node_id = "blfs:app";
    app.xml_id = "app";
    app.name = "Example App";
    app.book = BookSource::BLFS;
    app.buildable = true;
    app.estimated_sbu = 1.0;
    app.estimated_disk_mb = 20.0;
    app.menu_path = {"Desktop", "Applications"};

    PackageNode required;
    required.node_id = "blfs:required";
    required.xml_id = "required";
    required.name = "Required Library";
    required.book = BookSource::BLFS;
    required.buildable = true;
    required.estimated_sbu = 2.0;
    required.estimated_disk_mb = 40.0;
    required.menu_path = {"Libraries", "Core"};

    PackageNode recommended;
    recommended.node_id = "blfs:recommended";
    recommended.xml_id = "recommended";
    recommended.name = "Recommended Library";
    recommended.book = BookSource::BLFS;
    recommended.buildable = true;
    recommended.estimated_sbu = 4.0;
    recommended.estimated_disk_mb = 60.0;

    PackageNode optional;
    optional.node_id = "blfs:optional";
    optional.xml_id = "optional";
    optional.name = "Optional Library";
    optional.book = BookSource::BLFS;
    optional.buildable = true;
    optional.estimated_sbu = 8.0;
    optional.estimated_disk_mb = 80.0;

    app.dependencies.required = {"required"};
    required.dependencies.recommended = {"recommended"};
    recommended.dependencies.optional = {"optional"};
    const std::vector<PackageNode> packages =
        {base, app, required, recommended, optional};

    PackageBrowserState state(
        packages, {"blfs:app"}, false, false);
    assert(state.is_explicitly_selected("blfs:app"));
    assert(state.is_implied("blfs:required"));
    assert(!state.is_implied("blfs:recommended"));
    assert(!state.is_implied("blfs:optional"));
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);
    assert(state.required_by_roots("blfs:required") ==
           std::vector<std::string>{"blfs:app"});

    state.set_include_recommended(true);
    assert(state.is_implied("blfs:recommended"));
    assert(!state.is_implied("blfs:optional"));
    assert(state.selected_estimated_sbu() == 17.0);
    assert(state.selected_estimated_disk_mb() == 1144.0);
    state.set_include_optional(true);
    assert(state.is_implied("blfs:optional"));
    assert(state.selected_estimated_sbu() == 25.0);
    assert(state.selected_estimated_disk_mb() == 1224.0);
    state.set_include_optional(false);
    assert(state.selected_estimated_sbu() == 17.0);
    assert(state.selected_estimated_disk_mb() == 1144.0);
    state.set_include_recommended(false);
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);

    assert(!state.toggle_package(base));
    assert(state.toggle_package(app));
    assert(!state.is_explicitly_selected("blfs:app"));
    assert(state.selected_estimated_sbu() == 10.0);
    assert(state.selected_estimated_disk_mb() == 1024.0);
    assert(state.toggle_package(app));
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);

    assert(state.package_trees[2].children[0].title == "Desktop");
    state.selected_indexes[2] = 0;
    assert(state.open_selected_folder(2));
    assert(state.breadcrumb(2) == "Desktop");
    state.set_search_query("Required");
    assert(!state.navigation_stacks[2].empty());
    state.clear_search();
    assert(state.breadcrumb(2) == "Desktop");
    state.navigate_up(2);
    assert(state.navigation_stacks[2].empty());

    state.set_search_query("library");
    assert(!state.display_labels[2].empty());
    state.clear_search();
    state.show_selected_only = true;
    state.rebuild_lists();
    bool has_unselected = false;
    for (const PackageMenuEntry &entry : state.menu_entries[2])
    {
        if (!entry.is_submenu)
        {
            const PackageNode &package =
                packages[entry.package_index];
            if (!state.is_explicitly_selected(package.node_id) &&
                !state.is_implied(package.node_id))
                has_unselected = true;
        }
    }
    assert(!has_unselected);

    std::cout << "All package browser state tests passed!\n";
    return 0;
}
