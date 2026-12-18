#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/tui/FirmwarePicker.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include "alfs/tui/PlaceholderSettings.hpp"
#include "alfs/tui/RevisionPicker.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "TestTempDir.hpp"

namespace
{
/// @brief Checks the Book Placeholders page list and how edited values are stored.
/// @throws std::runtime_error If the temporary rules file cannot be parsed.
void test_placeholder_settings()
{
    using namespace alfs::core;
    using namespace alfs::tui;
    const auto rules_path = alfs::test::make_temp_file("alfs-next-tui-placeholders", ".toml");
    {
        std::ofstream rules_file(rules_path);
        rules_file << "[aliases]\n\"<LOGIN>\" = \"<username>\"\n"
                      "[defaults]\n\"<example.org>\" = \"{domain}\"\n"
                      "[descriptions]\n\"<username>\" = \"Login name\"\n";
    }
    const PlaceholderRules rules = PlaceholderRules::load_from_file(rules_path);
    std::filesystem::remove(rules_path);

    const auto package = [](std::string id, BookSource book, std::vector<std::string> names)
    {
        PackageNode node;
        node.node_id = std::move(id);
        node.book = book;
        node.user_placeholders = std::move(names);
        return node;
    };
    const std::vector<PackageNode> packages = {
        package("blfs:cups", BookSource::BLFS, {"<username>"}),
        package("blfs:postfix", BookSource::BLFS, {"<LOGIN>", "<example.org>"}),
        package("blfs:qemu", BookSource::BLFS, {"<username>", "<vm>"}),
        package("glfs:alsa-utils", BookSource::GLFS, {"<username>"}),
        package("blfs:mariadb", BookSource::BLFS, {"<new-password>"})};
    DistroConfig config;
    config.domain_name = "example.hu";
    config.replaceables = {{"<LOGIN>", "old"}};

    const std::vector<PlaceholderSetting> settings = list_placeholder_settings(
        packages, [](const PackageNode &node) { return node.node_id != "blfs:qemu"; }, rules,
        config);
    assert(settings.size() == 3);
    // A password a package asks for is listed with its default.
    assert(settings[1].key == "<new-password>" && settings[1].default_value == "alfs-default");
    assert((settings[1].packages == std::vector<std::string>{"blfs:mariadb"}));
    assert(settings[0].key == "<example.org>");
    assert(settings[0].default_value == "example.hu" && !settings[0].configured);
    assert(settings[0].effective_value() == "example.hu");
    assert(settings[2].key == "<username>");
    assert((settings[2].spellings == std::vector<std::string>{"<username>", "<LOGIN>"}));
    assert((settings[2].packages ==
            std::vector<std::string>{"blfs:cups", "blfs:postfix", "glfs:alsa-utils"}));
    assert(!settings[2].default_value && settings[2].configured == "old");
    assert(settings[2].effective_value() == "old");
    assert(settings[2].description == "Login name");

    // A value is stored under the key and replaces the one written under an alias.
    store_placeholder_value(config, rules, "<username>", BookSource::BLFS, "pkr");
    assert((config.replaceables == std::map<std::string, std::string>{{"<username>", "pkr"}}));
    // The default is not stored, an empty value overriding it is, another value is.
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "example.hu");
    assert(!config.replaceables.contains("<example.org>"));
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "");
    assert(config.replaceables.at("<example.org>").empty());
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "other.hu");
    assert(config.replaceables.at("<example.org>") == "other.hu");
    // Without a default an empty value removes the entry.
    store_placeholder_value(config, rules, "<username>", BookSource::BLFS, "");
    assert(!config.replaceables.contains("<username>"));
    // A password: the default and an empty value are not stored, another one is.
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "alfs-default");
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "");
    assert(!config.replaceables.contains("<new-password>"));
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "s3cret");
    assert(config.replaceables.at("<new-password>") == "s3cret");
}
/// @brief Checks the firmware revision list: default, progress, releases, branches, and status.
void test_firmware_picker()
{
    using alfs::runner::FirmwareRef;
    using alfs::runner::FirmwareRepo;
    using namespace alfs::tui;
    FirmwareRefState state;
    state.loading = true;
    auto entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    assert(entries.size() == 3);
    assert(entries[0].action == FirmwarePickAction::Store && entries[0].value.empty());
    assert(entries[1].action == FirmwarePickAction::None);
    assert(entries[2].action == FirmwarePickAction::Custom);
    assert(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "").empty());

    state.loading = false;
    state.error = "offline";
    entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    assert(entries[1].action == FirmwarePickAction::Retry &&
           entries[1].row.find("offline") != std::string::npos);

    state.error.clear();
    const std::string hash(40, 'a');
    state.refs = std::vector<FirmwareRef>{{"main", hash, false},
                                          {"20250101", hash, true},
                                          {"20261124", hash, true},
                                          {"other-tag", hash, true}};
    entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    // Newest release, the releases newest first, the branch, Custom value.
    assert(entries.size() == 5);
    assert(entries[0].row.find("now 20261124") != std::string::npos);
    assert(entries[1].value == "20261124" && entries[2].value == "20250101");
    assert(entries[3].value == "main" && entries[3].row.find("branch") != std::string::npos);
    assert(entries[4].action == FirmwarePickAction::Custom);
    assert(initial_firmware_pick(entries, "") == 0);
    assert(initial_firmware_pick(entries, "20250101") == 2);
    assert(initial_firmware_pick(entries, "other-tag") == 4);
    assert(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "") == "→ 20261124");
    assert(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "main") == "branch");
    assert(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, std::string(40, 'b')) ==
           "commit");
    assert(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "nope").starts_with("⚠"));
}

/// @brief Checks the single base-book tab and its LFS <-> MLFS reload.
///
/// @details The first tab lists whichever base book the package list holds;
/// replacing the list contents and calling reload_packages switches it while
/// keeping explicit BLFS selections. An absent base book still names the tab.
/// @throws None.
void test_base_book_tab()
{
    using alfs::core::BookSource;
    using alfs::core::PackageNode;
    using alfs::tui::PackageBrowserState;
    const auto make = [](const std::string &id, BookSource book)
    {
        PackageNode node;
        node.node_id = id;
        node.xml_id = id.substr(id.find(':') + 1);
        node.name = node.xml_id;
        node.book = book;
        node.buildable = true;
        node.menu_path = {"Folder"};
        return node;
    };
    std::vector<PackageNode> packages = {make("lfs:gcc", BookSource::LFS),
                                         make("blfs:wget", BookSource::BLFS)};
    PackageBrowserState state(packages, {"blfs:wget", "lfs:gcc"}, false, false);
    assert(state.book_name(0) == "LFS" && state.book_source(0) == BookSource::LFS);
    assert(state.book_tab_labels[0] == "1:LFS" && state.book_tab_labels[1] == "2:BLFS(1)");
    assert(state.book_name(1) == "BLFS" && state.book_name(4) == "CUSTOM");
    assert(state.book_name(5) == "UNKNOWN");

    packages[0] = make("mlfs:gcc", BookSource::MLFS);
    state.reload_packages(BookSource::MLFS);
    assert(state.book_name(0) == "MLFS" && state.book_tab_labels[0] == "1:MLFS");
    assert(state.is_explicitly_selected("blfs:wget"));
    assert(state.package_trees[0].children.size() == 1);
    assert(state.package_trees[0].children[0].package_indexes.size() == 1);

    packages.erase(packages.begin());
    state.reload_packages(BookSource::MLFS);
    assert(state.book_name(0) == "MLFS" && state.package_trees[0].children.empty());

    const std::vector<PackageNode> mlfs_only = {make("mlfs:glibc", BookSource::MLFS)};
    const PackageBrowserState mlfs_state(mlfs_only, {}, false, false);
    assert(mlfs_state.book_source(0) == BookSource::MLFS);
}

/// @brief Checks the revision picker's type list and its filtered, paged lists.
/// @throws std::invalid_argument If a book source is unknown.
void test_revision_picker()
{
    using namespace alfs::tui;
    using alfs::parser::RevisionRef;
    using alfs::parser::RevisionRefKind;
    const auto mlfs = alfs::parser::make_book_policy(alfs::core::BookSource::MLFS);

    // Without a checkout only the empty value and a typed value are offered.
    const std::vector<RevisionTypeEntry> offline =
        revision_type_entries(RevisionCatalog{}, *mlfs, "multilib branch", "multilib");
    assert(offline.size() == 2 && offline[0].action == RevisionAction::ConfiguredBranch);
    assert(offline[1].action == RevisionAction::Custom);

    RevisionCatalog catalog;
    catalog.checkout = true;
    catalog.head = RevisionRef{
        .name = "abc1234", .hash = std::string(40, 'a'), .date = "2026-12-01", .subject = "Head"};
    catalog.branches = {{"xry111/multilib", std::string(40, 'b'), "2026-12-02", ""},
                        {"multilib", std::string(40, 'c'), "2026-11-21", ""}};
    catalog.tags = {{"ml-12.0rc1", std::string(40, 'd'), "2026-10-01", ""},
                    {"ml-13.1", std::string(40, 'e'), "2026-09-01", ""}};
    const std::vector<RevisionTypeEntry> types =
        revision_type_entries(catalog, *mlfs, "multilib branch", "multilib");
    assert(types[1].value == std::string(12, 'a'));
    assert(types[2].value == "ml-13.1" && types[3].value == "multilib");
    assert(types[4].row.value == "Branch... (1)" && types[5].row.value == "Tag... (1)");
    assert(types.back().action == RevisionAction::Fetch);
    assert(format_revision_types(types).size() == types.size());
    assert(initial_revision_type(types, "") == 0 && initial_revision_type(types, "ml-13.1") == 2);
    assert(types.at(static_cast<std::size_t>(initial_revision_type(types, "other"))).action ==
           RevisionAction::Custom);

    RevisionList tags;
    tags.kind = RevisionRefKind::Tag;
    tags.refs = catalog.tags;
    rebuild_revision_list(tags, *mlfs);
    assert(tags.shown.size() == 1 && tags.actions.back().kind == RevisionRowKind::ShowAll);
    tags.show_all = true;
    tags.filter = "RC1";
    rebuild_revision_list(tags, *mlfs);
    assert(tags.shown.size() == 1 && tags.shown[0].name == "ml-12.0rc1");
    assert(tags.actions.size() == 1);

    RevisionList commits;
    commits.kind = RevisionRefKind::Commit;
    for (int index = 0; index < 60; ++index)
    {
        commits.refs.push_back({"c" + std::to_string(index), std::string(40, 'f'), "2026-01-01",
                                "Change " + std::to_string(index)});
    }
    rebuild_revision_list(commits, *mlfs);
    assert(commits.shown.size() == alfs::parser::kRevisionPageSize);
    assert(commits.actions.back().kind == RevisionRowKind::ShowMore);
    assert(commits.rows[0].find("Change 0") != std::string::npos);
    assert(revision_pin_value(RevisionRefKind::Commit, commits.shown[0]) == std::string(12, 'f'));
    commits.limit += alfs::parser::kRevisionPageSize;
    rebuild_revision_list(commits, *mlfs);
    assert(commits.shown.size() == 60 && commits.actions.back().kind == RevisionRowKind::Ref);
}
} // namespace

/// @brief Verifies package browser tree, filtering, selection, and closure behavior.
///
/// @return Zero when all browser-state assertions pass.
/// @throws None.
int main()
{
    using namespace alfs::core;
    using namespace alfs::tui;
    test_base_book_tab();
    test_revision_picker();

    const std::vector<std::pair<std::string, ProfileComponents>> profile_cases = {
        {"lfs", {.base_system = "lfs", .book_focus = "base"}},
        {"mlfs", {.base_system = "mlfs", .book_focus = "base"}},
        {"blfs-lfs", {.base_system = "lfs", .book_focus = "blfs"}},
        {"blfs-mlfs", {.base_system = "mlfs", .book_focus = "blfs"}},
        {"glfs", {.base_system = "mlfs", .book_focus = "glfs"}},
        {"slfs-lfs", {.base_system = "lfs", .book_focus = "slfs"}},
        {"slfs-mlfs", {.base_system = "mlfs", .book_focus = "slfs"}}};
    for (const auto &[profile, expected] : profile_cases)
    {
        const ProfileComponents decomposed = decompose_profile(profile);
        assert(decomposed.base_system == expected.base_system);
        assert(decomposed.book_focus == expected.book_focus);
        assert(compose_profile(decomposed.base_system, decomposed.book_focus) == profile);
    }
    assert(compose_profile("lfs", "glfs") == "glfs");
    assert(compose_profile("mlfs", "glfs") == "glfs");

    PackageNode base;
    base.node_id = "lfs:gcc";
    base.xml_id = "gcc";
    base.name = "GCC";
    base.book = BookSource::LFS;
    base.buildable = true;
    base.estimated_sbu = 10.0;
    base.estimated_disk_mb = 1024.0;
    base.menu_path = {"Core", "Toolchain"};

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
    required.menu_path = {"Desktop", "Applications", "Support"};

    PackageNode recommended;
    recommended.node_id = "blfs:recommended";
    recommended.xml_id = "recommended";
    recommended.name = "Recommended Library";
    recommended.book = BookSource::BLFS;
    recommended.buildable = true;
    recommended.estimated_sbu = 4.0;
    recommended.estimated_disk_mb = 60.0;
    recommended.menu_path = {"Desktop", "Applications", "Support", "Extras"};

    PackageNode optional;
    optional.node_id = "blfs:optional";
    optional.xml_id = "optional";
    optional.name = "Optional Library";
    optional.book = BookSource::BLFS;
    optional.buildable = true;
    optional.estimated_sbu = 8.0;
    optional.estimated_disk_mb = 80.0;
    optional.menu_path = {"Desktop", "Applications", "Support", "Extras", "Tools"};

    app.dependencies.required = {"required"};
    required.dependencies.recommended = {"recommended"};
    recommended.dependencies.optional = {"optional"};
    const std::vector<PackageNode> packages = {base, app, required, recommended, optional};

    PackageBrowserState state(packages, {"blfs:app"}, false, false);
    assert(state.is_explicitly_selected("blfs:app"));
    assert(state.is_implied("blfs:required"));
    assert(!state.is_implied("blfs:recommended"));
    assert(!state.is_implied("blfs:optional"));
    assert((state.dependency_paths_to("blfs:required") ==
            std::vector<std::vector<std::string>>{{"blfs:app", "blfs:required"}}));
    assert(state.dependency_paths_to("blfs:recommended").empty());
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);
    assert(state.required_by_roots("blfs:required") == std::vector<std::string>{"blfs:app"});

    state.set_include_recommended(true);
    assert(state.is_implied("blfs:recommended"));
    assert(!state.is_implied("blfs:optional"));
    assert(
        (state.dependency_paths_to("blfs:recommended") ==
         std::vector<std::vector<std::string>>{{"blfs:app", "blfs:required", "blfs:recommended"}}));
    assert(state.dependency_paths_to("blfs:optional").empty());
    assert(state.selected_estimated_sbu() == 17.0);
    assert(state.selected_estimated_disk_mb() == 1144.0);
    state.set_include_optional(true);
    assert(state.is_implied("blfs:optional"));
    assert((state.dependency_paths_to("blfs:optional") ==
            std::vector<std::vector<std::string>>{
                {"blfs:app", "blfs:required", "blfs:recommended", "blfs:optional"}}));
    assert(state.selected_estimated_sbu() == 25.0);
    assert(state.selected_estimated_disk_mb() == 1224.0);
    state.set_include_optional(false);
    assert(state.selected_estimated_sbu() == 17.0);
    assert(state.selected_estimated_disk_mb() == 1144.0);
    state.set_include_recommended(false);
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);
    assert(state.dependency_paths_to("blfs:optional").empty());

    assert(!state.toggle_package(base));
    assert(state.toggle_package(app));
    assert(!state.is_explicitly_selected("blfs:app"));
    assert(state.selected_estimated_sbu() == 10.0);
    assert(state.selected_estimated_disk_mb() == 1024.0);
    assert(state.toggle_package(app));
    assert(state.selected_estimated_sbu() == 13.0);
    assert(state.selected_estimated_disk_mb() == 1084.0);

    assert(state.package_trees[1].children[0].title == "Desktop");
    state.selected_indexes[1] = 0;
    assert(state.open_selected_folder(1));
    assert(state.breadcrumb(1) == "Desktop");
    state.set_search_query("Required");
    assert(!state.navigation_stacks[1].empty());
    state.clear_search();
    assert(state.breadcrumb(1) == "Desktop");
    state.navigate_up(1);
    assert(state.navigation_stacks[1].empty());

    PackageBrowserState bulk_state(packages, {}, false, false);
    bulk_state.selected_indexes[1] = 0;
    assert(bulk_state.set_folder_selected(1, true) == 4);
    assert(bulk_state.selected_set.size() == 4);
    assert(!bulk_state.selected_set.contains("lfs:gcc"));
    assert(bulk_state.set_folder_selected(1, false) == 4);
    assert(bulk_state.selected_set.empty());
    assert(bulk_state.set_folder_selected(1, false) == 0);

    bulk_state.selected_indexes[0] = 0;
    assert(bulk_state.set_folder_selected(0, true) == 0);
    assert(!bulk_state.selected_set.contains("lfs:gcc"));
    bulk_state.set_search_query("Example App");
    assert(bulk_state.set_folder_selected(1, true) == 0);
    bulk_state.clear_search();
    bulk_state.show_selected_only = true;
    bulk_state.rebuild_lists();
    assert(bulk_state.set_folder_selected(1, true) == 0);

    PackageBrowserState jump_state(packages, {"blfs:app"}, false, false);
    jump_state.set_search_query("Required");
    jump_state.show_selected_only = true;
    jump_state.rebuild_lists();
    assert(jump_state.jump_to_package(1, 2));
    assert(jump_state.search_query.empty());
    assert(!jump_state.show_selected_only);
    assert(jump_state.breadcrumb(1) == "Desktop / Applications / Support");
    const int jumped_index = jump_state.selected_indexes[1];
    assert(jumped_index >= 0);
    assert(jump_state.menu_entries[1][static_cast<std::size_t>(jumped_index)].package_index == 2);
    jump_state.clear_search();
    assert(jump_state.breadcrumb(1) == "Desktop / Applications / Support");

    state.set_search_query("library");
    assert(!state.display_labels[1].empty());
    state.clear_search();
    state.show_selected_only = true;
    state.rebuild_lists();
    bool has_unselected = false;
    for (const PackageMenuEntry &entry : state.menu_entries[1])
    {
        if (!entry.is_submenu)
        {
            const PackageNode &package = packages[entry.package_index];
            if (!state.is_explicitly_selected(package.node_id) &&
                !state.is_implied(package.node_id))
                has_unselected = true;
        }
    }
    assert(!has_unselected);

    PackageNode mail_client;
    mail_client.node_id = "blfs:mail-client";
    mail_client.xml_id = "mail-client";
    mail_client.name = "Mail Client";
    mail_client.book = BookSource::BLFS;
    mail_client.dependencies.required = {"server-mail"};
    PackageNode postfix;
    postfix.node_id = "blfs:postfix";
    postfix.xml_id = "postfix";
    postfix.book = BookSource::BLFS;
    PackageNode exim;
    exim.node_id = "blfs:exim";
    exim.xml_id = "exim";
    exim.book = BookSource::BLFS;
    const std::vector<PackageNode> mail_packages = {mail_client, postfix, exim};
    PackageBrowserState mail_state(mail_packages, {"blfs:mail-client"}, false, false, "exim");
    assert(mail_state.is_implied("blfs:exim"));
    assert(!mail_state.is_implied("blfs:postfix"));
    assert((mail_state.dependency_paths_to("blfs:exim") ==
            std::vector<std::vector<std::string>>{{"blfs:mail-client", "blfs:exim"}}));
    mail_state.set_mta("postfix");
    assert(mail_state.is_implied("blfs:postfix"));
    assert(!mail_state.is_implied("blfs:exim"));
    mail_state.set_mta("");
    assert(!mail_state.is_implied("blfs:postfix"));
    assert(mail_state.dependency_paths_to("blfs:postfix").empty());

    // Regression test: selected_indexes stays aligned with menu_entries across
    // multi-entry folder transitions and search clearing.
    PackageNode folder_a_pkg;
    folder_a_pkg.node_id = "blfs:pkg-a";
    folder_a_pkg.xml_id = "pkg-a";
    folder_a_pkg.name = "Package A";
    folder_a_pkg.book = BookSource::BLFS;
    folder_a_pkg.menu_path = {"Folder A"};
    PackageNode folder_b_pkg1;
    folder_b_pkg1.node_id = "blfs:pkg-b1";
    folder_b_pkg1.xml_id = "pkg-b1";
    folder_b_pkg1.name = "Package B1";
    folder_b_pkg1.book = BookSource::BLFS;
    folder_b_pkg1.menu_path = {"Folder B"};
    PackageNode folder_b_pkg2;
    folder_b_pkg2.node_id = "blfs:pkg-b2";
    folder_b_pkg2.xml_id = "pkg-b2";
    folder_b_pkg2.name = "Package B2";
    folder_b_pkg2.book = BookSource::BLFS;
    folder_b_pkg2.menu_path = {"Folder B"};
    const std::vector<PackageNode> nav_packages = {folder_a_pkg, folder_b_pkg1, folder_b_pkg2};
    PackageBrowserState nav_state(nav_packages, {}, false, false);
    const size_t blfs_book = 1;
    assert(nav_state.menu_entries[blfs_book].size() == 2);
    assert(nav_state.menu_entries[blfs_book][0].submenu->title == "Folder A");
    assert(nav_state.menu_entries[blfs_book][1].submenu->title == "Folder B");

    nav_state.selected_indexes[blfs_book] = 1;
    nav_state.open_selected_folder(blfs_book);
    assert(nav_state.selected_indexes[blfs_book] == 0);
    assert(nav_state.menu_entries[blfs_book][0].is_back);
    assert(nav_state.menu_entries[blfs_book].size() == 3);

    nav_state.selected_indexes[blfs_book] = 2;
    nav_state.navigate_up(blfs_book);
    assert(nav_state.selected_indexes[blfs_book] == 1);
    assert(nav_state.menu_entries[blfs_book][1].is_submenu);
    assert(nav_state.menu_entries[blfs_book][1].submenu->title == "Folder B");

    const std::string saved_breadcrumb = nav_state.breadcrumb(blfs_book);
    nav_state.set_search_query("Package B2");
    nav_state.clear_search();
    assert(nav_state.breadcrumb(blfs_book) == saved_breadcrumb);
    assert(nav_state.selected_indexes[blfs_book] == 1);

    // BookSource::Custom appears under book index 4 (5:CUSTOM) and can be toggled.
    PackageNode custom_pkg;
    custom_pkg.node_id = "custom:my-tool";
    custom_pkg.xml_id = "my-tool";
    custom_pkg.name = "My Custom Tool";
    custom_pkg.book = BookSource::Custom;
    custom_pkg.buildable = true;
    custom_pkg.menu_path = {"Custom"};
    const std::vector<PackageNode> custom_packages = {custom_pkg};
    PackageBrowserState custom_state(custom_packages, {}, false, false);
    assert(custom_state.book_tab_labels.size() == 5);
    assert(custom_state.book_tab_labels[4].starts_with("5:CUSTOM"));
    custom_state.open_selected_folder(4);
    assert(custom_state.menu_entries[4].size() == 2);
    custom_state.toggle_package(custom_pkg);
    assert(custom_state.is_explicitly_selected("custom:my-tool"));

    // Grouped packages (Xorg Libraries style) open like folders whose members
    // can be selected individually; folders show aggregated selection markers.
    {
        PackageNode group;
        group.node_id = "blfs:xorg7-lib";
        group.xml_id = "xorg7-lib";
        group.name = "Xorg Libraries";
        group.book = BookSource::BLFS;
        group.buildable = true;
        group.estimated_sbu = 3.0;
        group.menu_path = {"X"};
        for (const std::string file : {"libA-1.0.tar.xz", "libB-2.1.tar.xz", "libC-3.tar.xz"})
        {
            group.steps.push_back(
                {CommandRole::Build, {"build " + file}, false, "package:" + file});
            group.artifacts.push_back({"https://example.test/" + file, file, "", "", false});
        }
        PackageNode single = app;
        single.node_id = "blfs:single";
        single.xml_id = "single";
        single.menu_path = {"X"};
        const std::vector<PackageNode> grouped_packages = {group, single};
        PackageBrowserState state(grouped_packages, {}, false, false);
        assert(state.members_of(0).size() == 3);
        assert(state.members_of(0)[1].name == "libB");
        assert(state.members_of(0)[1].label == "libB-2.1");
        assert(state.display_labels[1].front() == "[+] X");
        state.open_selected_folder(1);
        assert(state.menu_entries[1][1].is_submenu && state.menu_entries[1][1].submenu->is_group());
        assert(state.display_labels[1][1] == "[+] Xorg Libraries  (0/3)");

        assert(state.toggle_member(group, 1));
        assert(state.selected_set.contains("blfs:xorg7-lib/libB"));
        assert(state.package_selection(group) == SelectionState::Partial);
        assert(state.display_labels[1][1] == "[~] Xorg Libraries  (1/3)");
        assert(std::abs(state.selected_estimated_sbu() - 1.0) < 1e-9);
        state.toggle_member(group, 0);
        state.toggle_member(group, 2);
        assert(state.selected_set.size() == 1 && state.selected_set.contains("blfs:xorg7-lib"));
        assert(state.display_labels[1][1] == "[*] Xorg Libraries  (3/3)");
        state.toggle_member(group, 0);
        assert(!state.selected_set.contains("blfs:xorg7-lib"));
        assert(state.selected_set.contains("blfs:xorg7-lib/libB") &&
               state.selected_set.contains("blfs:xorg7-lib/libC"));

        state.selected_indexes[1] = 1;
        assert(state.open_selected_folder(1));
        assert(state.display_labels[1].size() == 4);
        assert(state.display_labels[1][1] == "[ ] libA-1.0");
        assert(state.display_labels[1][2] == "[X] libB-2.1");
        assert(state.menu_entries[1][2].subpackage_index == 1);
        state.navigate_up(1);
        state.navigate_up(1);
        assert(state.display_labels[1].front() == "[~] X  (1/2)");
        state.selected_indexes[1] = 0;
        (void)state.set_folder_selected(1, true);
        assert(state.display_labels[1].front() == "[*] X  (2/2)");
        assert(state.selected_set.size() == 2);

        state.set_search_query("libC");
        assert(state.display_labels[1].size() == 1 &&
               state.menu_entries[1][0].subpackage_index == 2);
        state.clear_search();
    }

    test_placeholder_settings();

    test_firmware_picker();
    std::cout << "All package browser state tests passed!\n";
    return 0;
}
