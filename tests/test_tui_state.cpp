#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/tui/CustomPackageInfo.hpp"
#include "alfs/tui/FirmwarePicker.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include "alfs/tui/PlaceholderSettings.hpp"
#include "alfs/tui/RevisionPicker.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Checks the Book Placeholders page list and how edited values are stored.
/// @throws std::runtime_error If the temporary rules file cannot be parsed or a check fails.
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
    require(settings.size() == 3, "the page lists the three placeholders of the shown packages");
    // A password a package asks for is listed with its default.
    require(settings[1].key == "<new-password>" && settings[1].default_value == "alfs-default",
            "a password placeholder is listed with its default");
    require(settings[1].packages == std::vector<std::string>{"blfs:mariadb"},
            "the password placeholder names the package that asks for it");
    require(settings[0].key == "<example.org>", "placeholders are sorted by key");
    require(settings[0].default_value == "example.hu" && !settings[0].configured,
            "an unconfigured placeholder shows its default");
    require(settings[0].effective_value() == "example.hu",
            "an unconfigured placeholder uses its default");
    require(settings[2].key == "<username>", "the username placeholder comes last");
    require(settings[2].spellings == std::vector<std::string>{"<username>", "<LOGIN>"},
            "the username placeholder collects its spellings");
    require(settings[2].packages ==
                std::vector<std::string>{"blfs:cups", "blfs:postfix", "glfs:alsa-utils"},
            "the username placeholder names every package that uses it");
    require(!settings[2].default_value && settings[2].configured == "old",
            "a configured placeholder without a default keeps its value");
    require(settings[2].effective_value() == "old", "a configured placeholder uses its value");
    require(settings[2].description == "Login name", "the placeholder keeps its description");

    // A value is stored under the key and replaces the one written under an alias.
    store_placeholder_value(config, rules, "<username>", BookSource::BLFS, "pkr");
    require(config.replaceables == std::map<std::string, std::string>{{"<username>", "pkr"}},
            "a value is stored under the key and replaces the one under an alias");
    // The default is not stored, an empty value overriding it is, another value is.
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "example.hu");
    require(!config.replaceables.contains("<example.org>"), "the default value is not stored");
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "");
    require(config.replaceables.at("<example.org>").empty(),
            "an empty value overriding the default is stored");
    store_placeholder_value(config, rules, "<example.org>", BookSource::BLFS, "other.hu");
    require(config.replaceables.at("<example.org>") == "other.hu",
            "another value replaces the stored one");
    // Without a default an empty value removes the entry.
    store_placeholder_value(config, rules, "<username>", BookSource::BLFS, "");
    require(!config.replaceables.contains("<username>"),
            "without a default an empty value removes the entry");
    // A password: the default and an empty value are not stored, another one is.
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "alfs-default");
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "");
    require(!config.replaceables.contains("<new-password>"),
            "clearing a value back to its default removes the entry");
    store_placeholder_value(config, rules, "<new-password>", BookSource::BLFS, "s3cret");
    require(config.replaceables.at("<new-password>") == "s3cret", "a password value is stored");
}
/// @brief Checks the firmware revision list: default, progress, releases, branches, and status.
/// @throws std::runtime_error If a check fails.
void test_firmware_picker()
{
    using alfs::runner::FirmwareRef;
    using alfs::runner::FirmwareRepo;
    using namespace alfs::tui;
    FirmwareRefState state;
    state.loading = true;
    auto entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    require(entries.size() == 3,
            "while loading the list shows the default, progress and Custom rows");
    require(entries[0].action == FirmwarePickAction::Store && entries[0].value.empty(),
            "the first row stores the default revision");
    require(entries[1].action == FirmwarePickAction::None, "the progress row does nothing");
    require(entries[2].action == FirmwarePickAction::Custom,
            "the last row asks for a custom value");
    require(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "").empty(),
            "while loading there is no revision status");

    state.loading = false;
    state.error = "offline";
    entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    require(entries[1].action == FirmwarePickAction::Retry &&
                entries[1].row.find("offline") != std::string::npos,
            "a failed fetch shows a retry row with the error");

    state.error.clear();
    const std::string hash(40, 'a');
    state.refs = std::vector<FirmwareRef>{{"main", hash, false},
                                          {"20250101", hash, true},
                                          {"20261124", hash, true},
                                          {"other-tag", hash, true}};
    entries = firmware_pick_entries(FirmwareRepo::LinuxFirmware, state);
    // Newest release, the releases newest first, the branch, Custom value.
    require(entries.size() == 5,
            "the list shows the newest release, the releases, the branch and Custom");
    require(entries[0].row.find("now 20261124") != std::string::npos,
            "the default row names the newest release");
    require(entries[1].value == "20261124" && entries[2].value == "20250101",
            "releases are listed newest first");
    require(entries[3].value == "main" && entries[3].row.find("branch") != std::string::npos,
            "the branch is listed and marked as one");
    require(entries[4].action == FirmwarePickAction::Custom, "the Custom row comes last");
    require(initial_firmware_pick(entries, "") == 0, "no revision selects the default row");
    require(initial_firmware_pick(entries, "20250101") == 2, "a known release selects its row");
    require(initial_firmware_pick(entries, "other-tag") == 4,
            "an unknown revision selects the Custom row");
    require(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "") == "→ 20261124",
            "the default revision shows the newest release");
    require(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "main") == "branch",
            "a branch name shows as a branch");
    require(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, std::string(40, 'b')) ==
                "commit",
            "a full commit hash shows as a commit");
    require(firmware_revision_status(FirmwareRepo::LinuxFirmware, state, "nope").starts_with("⚠"),
            "an unknown revision shows a warning");
}

/// @brief Checks the single base-book tab and its LFS <-> MLFS reload.
///
/// @details The first tab lists whichever base book the package list holds;
/// replacing the list contents and calling reload_packages switches it while
/// keeping explicit BLFS selections. An absent base book still names the tab.
/// @throws std::runtime_error If a check fails.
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
    require(state.book_name(0) == "LFS" && state.book_source(0) == BookSource::LFS,
            "the first book tab is the LFS base book");
    require(state.book_tab_labels[0] == "1:LFS" && state.book_tab_labels[1] == "2:BLFS(1)",
            "book tabs are numbered and show selection counts");
    require(state.book_name(1) == "BLFS" && state.book_name(4) == "CUSTOM",
            "the BLFS and Custom tabs have their names");
    require(state.book_name(5) == "UNKNOWN", "an unknown book index has a placeholder name");

    packages[0] = make("mlfs:gcc", BookSource::MLFS);
    state.reload_packages(BookSource::MLFS);
    require(state.book_name(0) == "MLFS" && state.book_tab_labels[0] == "1:MLFS",
            "reloading with MLFS renames the base book tab");
    require(state.is_explicitly_selected("blfs:wget"), "reloading keeps the explicit selection");
    require(state.package_trees[0].children.size() == 1, "the reloaded base book has one folder");
    require(state.package_trees[0].children[0].package_indexes.size() == 1,
            "the reloaded folder lists the MLFS package");

    packages.erase(packages.begin());
    state.reload_packages(BookSource::MLFS);
    require(state.book_name(0) == "MLFS" && state.package_trees[0].children.empty(),
            "a base book without packages has no folders");

    const std::vector<PackageNode> mlfs_only = {make("mlfs:glibc", BookSource::MLFS)};
    const PackageBrowserState mlfs_state(mlfs_only, {}, false, false);
    require(mlfs_state.book_source(0) == BookSource::MLFS,
            "an MLFS-only package set makes MLFS the base book");
}

/// @brief Checks the revision picker's type list and its filtered, paged lists.
/// @throws std::invalid_argument If a book source is unknown.
/// @throws std::runtime_error If a check fails.
void test_revision_picker()
{
    using namespace alfs::tui;
    using alfs::parser::RevisionRef;
    using alfs::parser::RevisionRefKind;
    const auto mlfs = alfs::parser::make_book_policy(alfs::core::BookSource::MLFS);

    // Without a checkout only the empty value and a typed value are offered.
    const std::vector<RevisionTypeEntry> offline =
        revision_type_entries(RevisionCatalog{}, *mlfs, "multilib branch", "multilib");
    require(offline.size() == 2 && offline[0].action == RevisionAction::ConfiguredBranch,
            "without a checkout the list offers the configured branch first");
    require(offline[1].action == RevisionAction::Custom,
            "without a checkout the only other row asks for a typed value");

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
    require(types[1].value == std::string(12, 'a'),
            "the checked-out commit follows the default row");
    require(types[2].value == "ml-13.1" && types[3].value == "multilib",
            "the newest release tag and the configured branch follow");
    require(types[4].row.value == "Branch... (1)" && types[5].row.value == "Tag... (1)",
            "the branch and tag rows count the remaining refs");
    require(types.back().action == RevisionAction::Fetch, "the last row fetches the remote lists");
    require(format_revision_types(types).size() == types.size(),
            "every revision type gets a formatted row");
    require(initial_revision_type(types, "") == 0 && initial_revision_type(types, "ml-13.1") == 2,
            "the default and a known tag select their rows");
    require(types.at(static_cast<std::size_t>(initial_revision_type(types, "other"))).action ==
                RevisionAction::Custom,
            "an unknown revision selects the Custom row");

    RevisionList tags;
    tags.kind = RevisionRefKind::Tag;
    tags.refs = catalog.tags;
    rebuild_revision_list(tags, *mlfs);
    require(tags.shown.size() == 1 && tags.actions.back().kind == RevisionRowKind::ShowAll,
            "the tag list starts with one tag and a Show all row");
    tags.show_all = true;
    tags.filter = "RC1";
    rebuild_revision_list(tags, *mlfs);
    require(tags.shown.size() == 1 && tags.shown[0].name == "ml-12.0rc1",
            "the filter matches tags without case");
    require(tags.actions.size() == 1, "a filtered full list shows only the matching row");

    RevisionList commits;
    commits.kind = RevisionRefKind::Commit;
    for (int index = 0; index < 60; ++index)
    {
        commits.refs.push_back({"c" + std::to_string(index), std::string(40, 'f'), "2026-01-01",
                                "Change " + std::to_string(index)});
    }
    rebuild_revision_list(commits, *mlfs);
    require(commits.shown.size() == alfs::parser::kRevisionPageSize,
            "the commit list shows one page");
    require(commits.actions.back().kind == RevisionRowKind::ShowMore,
            "a full commit page ends with Show more");
    require(commits.rows[0].find("Change 0") != std::string::npos,
            "commit rows show the commit subject");
    require(revision_pin_value(RevisionRefKind::Commit, commits.shown[0]) == std::string(12, 'f'),
            "a commit is pinned by its short hash");
    commits.limit += alfs::parser::kRevisionPageSize;
    rebuild_revision_list(commits, *mlfs);
    require(commits.shown.size() == 60 && commits.actions.back().kind == RevisionRowKind::Ref,
            "Show more adds another page");
}

/// @brief Checks the package browser: the profile tabs, the book tree, filtering, selection,
///        dependency closure, and grouped packages.
/// @throws std::runtime_error If a check fails.
void test_package_browser()
{
    using namespace alfs::core;
    using namespace alfs::tui;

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
        require(decomposed.base_system == expected.base_system,
                "the profile splits into its base system");
        require(decomposed.book_focus == expected.book_focus,
                "the profile splits into its book focus");
        require(compose_profile(decomposed.base_system, decomposed.book_focus) == profile,
                "the profile parts compose back into the profile");
    }
    require(compose_profile("lfs", "glfs") == "glfs", "GLFS on an LFS base composes to glfs");
    require(compose_profile("mlfs", "glfs") == "glfs", "GLFS on an MLFS base composes to glfs");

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
    require(state.is_explicitly_selected("blfs:app"),
            "the selected package is explicitly selected");
    require(state.is_implied("blfs:required"), "a required dependency is implied");
    require(!state.is_implied("blfs:recommended"),
            "a recommended dependency is not implied by default");
    require(!state.is_implied("blfs:optional"), "an optional dependency is not implied by default");
    require(state.dependency_paths_to("blfs:required") ==
                std::vector<std::vector<std::string>>{{"blfs:app", "blfs:required"}},
            "the required dependency path starts at the selection");
    require(state.dependency_paths_to("blfs:recommended").empty(),
            "a recommended dependency has no path by default");
    require(state.selected_estimated_sbu() == 13.0,
            "the SBU estimate counts the selection and its required dependency");
    require(state.selected_estimated_disk_mb() == 1084.0,
            "the disk estimate counts the selection and its required dependency");
    require(state.required_by_roots("blfs:required") == std::vector<std::string>{"blfs:app"},
            "the required dependency names the selection that needs it");

    state.set_include_recommended(true);
    require(state.is_implied("blfs:recommended"),
            "including recommended dependencies implies them");
    require(!state.is_implied("blfs:optional"),
            "including recommended dependencies does not imply optional ones");
    require(state.dependency_paths_to("blfs:recommended") ==
                std::vector<std::vector<std::string>>{
                    {"blfs:app", "blfs:required", "blfs:recommended"}},
            "the recommended dependency path goes through the required one");
    require(state.dependency_paths_to("blfs:optional").empty(),
            "an optional dependency still has no path");
    require(state.selected_estimated_sbu() == 17.0,
            "the SBU estimate adds the recommended dependency");
    require(state.selected_estimated_disk_mb() == 1144.0,
            "the disk estimate adds the recommended dependency");
    state.set_include_optional(true);
    require(state.is_implied("blfs:optional"), "including optional dependencies implies them");
    require(state.dependency_paths_to("blfs:optional") ==
                std::vector<std::vector<std::string>>{
                    {"blfs:app", "blfs:required", "blfs:recommended", "blfs:optional"}},
            "the optional dependency path goes through the recommended one");
    require(state.selected_estimated_sbu() == 25.0,
            "the SBU estimate adds the optional dependency");
    require(state.selected_estimated_disk_mb() == 1224.0,
            "the disk estimate adds the optional dependency");
    state.set_include_optional(false);
    require(state.selected_estimated_sbu() == 17.0,
            "dropping optional dependencies lowers the SBU estimate");
    require(state.selected_estimated_disk_mb() == 1144.0,
            "dropping optional dependencies lowers the disk estimate");
    state.set_include_recommended(false);
    require(state.selected_estimated_sbu() == 13.0,
            "dropping recommended dependencies lowers the SBU estimate");
    require(state.selected_estimated_disk_mb() == 1084.0,
            "dropping recommended dependencies lowers the disk estimate");
    require(state.dependency_paths_to("blfs:optional").empty(),
            "dropping recommended dependencies removes the optional path");

    require(!state.toggle_package(base), "a base book package cannot be toggled");
    require(state.toggle_package(app), "a BLFS package can be toggled");
    require(!state.is_explicitly_selected("blfs:app"), "toggling clears the explicit selection");
    require(state.selected_estimated_sbu() == 10.0,
            "without a selection the SBU estimate counts the base book only");
    require(state.selected_estimated_disk_mb() == 1024.0,
            "without a selection the disk estimate counts the base book only");
    require(state.toggle_package(app), "the package can be toggled back");
    require(state.selected_estimated_sbu() == 13.0, "toggling back restores the SBU estimate");
    require(state.selected_estimated_disk_mb() == 1084.0,
            "toggling back restores the disk estimate");

    require(state.package_trees[1].children[0].title == "Desktop",
            "the BLFS tree starts with the Desktop folder");
    state.selected_indexes[1] = 0;
    require(state.open_selected_folder(1), "the selected folder opens");
    require(state.breadcrumb(1) == "Desktop", "the breadcrumb names the opened folder");
    state.set_search_query("Required");
    require(!state.navigation_stacks[1].empty(), "a search keeps the folder navigation");
    state.clear_search();
    require(state.breadcrumb(1) == "Desktop", "clearing the search restores the breadcrumb");
    state.navigate_up(1);
    require(state.navigation_stacks[1].empty(), "navigating up returns to the top");

    PackageBrowserState bulk_state(packages, {}, false, false);
    bulk_state.selected_indexes[1] = 0;
    require(bulk_state.set_folder_selected(1, true) == 4,
            "selecting a folder selects its four packages");
    require(bulk_state.selected_set.size() == 4, "the folder selection holds the four packages");
    require(!bulk_state.selected_set.contains("lfs:gcc"),
            "a folder selection leaves the base book alone");
    require(bulk_state.set_folder_selected(1, false) == 4,
            "clearing a folder removes its four packages");
    require(bulk_state.selected_set.empty(), "the folder selection is empty again");
    require(bulk_state.set_folder_selected(1, false) == 0,
            "clearing an empty folder changes nothing");

    bulk_state.selected_indexes[0] = 0;
    require(bulk_state.set_folder_selected(0, true) == 0, "base book folders cannot be selected");
    require(!bulk_state.selected_set.contains("lfs:gcc"), "base book packages stay unselected");
    bulk_state.set_search_query("Example App");
    require(bulk_state.set_folder_selected(1, true) == 0,
            "a folder cannot be selected while searching");
    bulk_state.clear_search();
    bulk_state.show_selected_only = true;
    bulk_state.rebuild_lists();
    require(bulk_state.set_folder_selected(1, true) == 0,
            "a folder cannot be selected while only selected packages show");

    PackageBrowserState jump_state(packages, {"blfs:app"}, false, false);
    jump_state.set_search_query("Required");
    jump_state.show_selected_only = true;
    jump_state.rebuild_lists();
    require(jump_state.jump_to_package(1, 2), "jumping to a package finds it");
    require(jump_state.search_query.empty(), "jumping clears the search");
    require(!jump_state.show_selected_only, "jumping shows all packages again");
    require(jump_state.breadcrumb(1) == "Desktop / Applications / Support",
            "jumping opens the package's folder");
    const int jumped_index = jump_state.selected_indexes[1];
    require(jumped_index >= 0, "jumping selects a row");
    require(jump_state.menu_entries[1][static_cast<std::size_t>(jumped_index)].package_index == 2,
            "the selected row is the package");
    jump_state.clear_search();
    require(jump_state.breadcrumb(1) == "Desktop / Applications / Support",
            "clearing the search keeps the jumped-to folder");

    state.set_search_query("library");
    require(!state.display_labels[1].empty(), "a search lists matching packages");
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
    require(!has_unselected, "only selected or implied packages show");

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
    require(mail_state.is_implied("blfs:exim"), "the chosen MTA is implied");
    require(!mail_state.is_implied("blfs:postfix"), "another MTA is not implied");
    require(mail_state.dependency_paths_to("blfs:exim") ==
                std::vector<std::vector<std::string>>{{"blfs:mail-client", "blfs:exim"}},
            "the chosen MTA path starts at the mail client");
    mail_state.set_mta("postfix");
    require(mail_state.is_implied("blfs:postfix"), "switching the MTA implies the new one");
    require(!mail_state.is_implied("blfs:exim"), "switching the MTA drops the old one");
    mail_state.set_mta("");
    require(!mail_state.is_implied("blfs:postfix"), "no MTA implies none");
    require(mail_state.dependency_paths_to("blfs:postfix").empty(),
            "no MTA leaves no path to an MTA");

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
    require(nav_state.menu_entries[blfs_book].size() == 2, "the BLFS book lists its two folders");
    require(nav_state.menu_entries[blfs_book][0].submenu->title == "Folder A",
            "the first folder comes first");
    require(nav_state.menu_entries[blfs_book][1].submenu->title == "Folder B",
            "the second folder comes second");

    nav_state.selected_indexes[blfs_book] = 1;
    nav_state.open_selected_folder(blfs_book);
    require(nav_state.selected_indexes[blfs_book] == 0, "opening a folder selects its first row");
    require(nav_state.menu_entries[blfs_book][0].is_back,
            "an opened folder starts with a back row");
    require(nav_state.menu_entries[blfs_book].size() == 3,
            "the opened folder lists the back row and its two packages");

    nav_state.selected_indexes[blfs_book] = 2;
    nav_state.navigate_up(blfs_book);
    require(nav_state.selected_indexes[blfs_book] == 1,
            "navigating up selects the folder just left");
    require(nav_state.menu_entries[blfs_book][1].is_submenu,
            "the folder just left is listed as a folder");
    require(nav_state.menu_entries[blfs_book][1].submenu->title == "Folder B",
            "the folder just left is the second one");

    const std::string saved_breadcrumb = nav_state.breadcrumb(blfs_book);
    nav_state.set_search_query("Package B2");
    nav_state.clear_search();
    require(nav_state.breadcrumb(blfs_book) == saved_breadcrumb,
            "clearing a search restores the breadcrumb");
    require(nav_state.selected_indexes[blfs_book] == 1,
            "clearing a search restores the selected row");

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
    require(custom_state.book_tab_labels.size() == 5, "a custom package adds the Custom tab");
    require(custom_state.book_tab_labels[4].starts_with("5:CUSTOM"),
            "the Custom tab is the fifth one");
    custom_state.open_selected_folder(4);
    require(custom_state.menu_entries[4].size() == 2,
            "the Custom folder lists the back row and the package");
    custom_state.toggle_package(custom_pkg);
    require(custom_state.is_explicitly_selected("custom:my-tool"),
            "a custom package can be selected");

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
        require(state.members_of(0).size() == 3, "the group lists its three members");
        require(state.members_of(0)[1].name == "libB", "members keep their names");
        require(state.members_of(0)[1].label == "libB-2.1",
                "members are labelled with name and version");
        require(state.display_labels[1].front() == "[+] X",
                "a folder with the group is marked as not selected");
        state.open_selected_folder(1);
        require(state.menu_entries[1][1].is_submenu && state.menu_entries[1][1].submenu->is_group(),
                "the group is a folder of members");
        require(state.display_labels[1][1] == "[+] Xorg Libraries  (0/3)",
                "the group shows no selected member");

        require(state.toggle_member(group, 1), "a member can be toggled");
        require(state.selected_set.contains("blfs:xorg7-lib/libB"),
                "a toggled member is stored as group/member");
        require(state.package_selection(group) == SelectionState::Partial,
                "one member makes the group partly selected");
        require(state.display_labels[1][1] == "[~] Xorg Libraries  (1/3)",
                "the group shows one selected member");
        require(std::abs(state.selected_estimated_sbu() - 1.0) < 1e-9,
                "the SBU estimate counts one member share");
        state.toggle_member(group, 0);
        state.toggle_member(group, 2);
        require(state.selected_set.size() == 1 && state.selected_set.contains("blfs:xorg7-lib"),
                "selecting every member stores the whole group");
        require(state.display_labels[1][1] == "[*] Xorg Libraries  (3/3)",
                "the group shows every member selected");
        state.toggle_member(group, 0);
        require(!state.selected_set.contains("blfs:xorg7-lib"),
                "dropping a member drops the whole group");
        require(state.selected_set.contains("blfs:xorg7-lib/libB") &&
                    state.selected_set.contains("blfs:xorg7-lib/libC"),
                "the remaining members stay selected");

        state.selected_indexes[1] = 1;
        require(state.open_selected_folder(1), "the group folder opens");
        require(state.display_labels[1].size() == 4,
                "the group folder lists the back row and three members");
        require(state.display_labels[1][1] == "[ ] libA-1.0",
                "an unselected member is marked as not selected");
        require(state.display_labels[1][2] == "[X] libB-2.1",
                "a selected member is marked as selected");
        require(state.menu_entries[1][2].subpackage_index == 1,
                "a member row knows its member index");
        state.navigate_up(1);
        state.navigate_up(1);
        require(state.display_labels[1].front() == "[~] X  (1/2)",
                "a folder with a partly selected group shows it partly selected");
        state.selected_indexes[1] = 0;
        (void)state.set_folder_selected(1, true);
        require(state.display_labels[1].front() == "[*] X  (2/2)",
                "selecting the folder selects all of it");
        require(state.selected_set.size() == 2,
                "the folder selection holds the group and the single package");

        state.set_search_query("libC");
        require(state.display_labels[1].size() == 1 &&
                    state.menu_entries[1][0].subpackage_index == 2,
                "a member search lists only the matching member");
        state.clear_search();
    }
}

/// @brief Checks what the menu shows about the upstream of custom packages.
/// @throws std::runtime_error If a package's state or lines are wrong.
void test_custom_package_info()
{
    const alfs::test::TempDir dir("alfs-tui-custom");
    const std::filesystem::path file = dir.path() / "custom.toml";
    std::ofstream(file) << "[[package]]\nid = \"hello\"\nbuild = \"meson\"\n"
                           "source = { type = \"github\", repo = \"example/hello\" }\n\n"
                           "[[package]]\nid = \"fresh\"\ncommands = [\"make\"]\n"
                           "source = { type = \"html\", url = \"https://example.org/f/\" }\n\n"
                           "[[package]]\nid = \"plain\"\nversion = \"1.0\"\n"
                           "commands = [\"make\"]\n";
    alfs::core::CustomSource github;
    github.type = alfs::core::CustomSourceType::GitHub;
    github.repo = "example/hello";
    alfs::core::CustomRelease release;
    release.version = "2.4.1";
    release.tag = "v2.4.1";
    release.url = "https://example.org/hello-2.4.1.tar.xz";
    release.filename = "hello-2.4.1.tar.xz";
    release.sha256 = std::string(64, 'a');
    release.source_key = alfs::core::custom_source_key(github, "");
    release.resolved_at = "2026-12-23T10:00:00Z";
    release.dependencies = {"pkg-config:glib-2.0"};
    alfs::core::write_custom_lock(alfs::core::custom_lock_path(file), {{"hello", release}},
                                  "custom.toml");
    const alfs::tui::CustomPackageInfoSet set = alfs::tui::load_custom_package_info(file);
    require(set.error.empty() && set.packages.size() == 3, "three packages: " + set.error);
    const std::vector<std::string> hello =
        alfs::tui::custom_package_info_lines(set.packages.at("hello"));
    require(hello == std::vector<std::string>{"Upstream: github example/hello",
                                              "Locked: 2.4.1 (tag v2.4.1), locked 2026-12-23",
                                              "Built with: build = \"meson\"",
                                              "Declared dependencies: pkg-config:glib-2.0"},
            "a locked package");
    require(set.packages.at("fresh").needs_update &&
                alfs::tui::custom_package_info_lines(set.packages.at("fresh"))
                    .at(1)
                    .starts_with("Not locked"),
            "an unlocked package asks for custom-update");
    require(set.packages.at("plain").source == "none" && !set.packages.at("plain").needs_update,
            "a recipe without a source");
    std::ofstream(file) << "[[package]]\nbroken";
    const alfs::tui::CustomPackageInfoSet broken = alfs::tui::load_custom_package_info(file);
    require(broken.packages.empty() && !broken.error.empty(), "an invalid file gives its error");
    require(alfs::tui::load_custom_package_info(dir.path() / "missing.toml").packages.empty(),
            "a missing file lists nothing");
    require(alfs::tui::command_changes_packages("custom-add") &&
                alfs::tui::command_changes_packages("custom-update") &&
                alfs::tui::command_changes_packages("fetch") &&
                !alfs::tui::command_changes_packages("plan"),
            "the commands that reload the packages");
}

} // namespace

/// @brief Verifies package browser tree, filtering, selection, and closure behavior.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("base_book_tab", test_base_book_tab);
    cases.run("revision_picker", test_revision_picker);
    cases.run("package_browser", test_package_browser);
    cases.run("placeholder_settings", test_placeholder_settings);
    cases.run("firmware_picker", test_firmware_picker);
    cases.run("custom_package_info", test_custom_package_info);
    return cases.finish();
}
