#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include <nlohmann/json.hpp>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
    /// @brief Writes a small text file, creating parent directories.
    /// @param path File to create.
    /// @param text File contents.
    /// @throws std::runtime_error If the file cannot be written.
    void write_file(const fs::path &path, const std::string &text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::trunc);
        if (!output)
            throw std::runtime_error("cannot write " + path.string());
        output << text;
    }

    /// @brief Builds an installed record with recorded dependencies.
    /// @param node_id Package node ID.
    /// @param explicit_install Whether the user requested the package.
    /// @param dependencies Build-time dependencies.
    /// @return Installed record.
    /// @throws None.
    InstalledPackageRecord record(const std::string &node_id, bool explicit_install,
                                  std::vector<std::string> dependencies = {})
    {
        InstalledPackageRecord result;
        result.node_id = node_id;
        result.book = node_id.substr(0, node_id.find(':'));
        result.explicit_install = explicit_install;
        result.dependencies = std::move(dependencies);
        result.dependencies_recorded = true;
        return result;
    }

    /// @brief Expects a callable to throw std::runtime_error.
    /// @param action Callable under test.
    /// @return True when the expected exception was thrown.
    /// @throws None.
    template <typename Action>
    bool throws(Action action)
    {
        try
        {
            action();
        }
        catch (const std::runtime_error &)
        {
            return true;
        }
        return false;
    }
} // namespace

/// @brief Exercises removal planning, reverse-dependency guards, and file cleanup.
/// @return Zero when all assertions pass.
int main()
{
    const fs::path root = fs::temp_directory_path() /
        ("alfs-next-removal-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path rootfs = root / "rootfs";
    const fs::path logs = root / "logs";
    fs::create_directories(rootfs / "etc");

    write_file(rootfs / "usr/lib/libbase.so", "base");
    write_file(rootfs / "usr/lib/liba.so", "a");
    write_file(rootfs / "usr/share/a/data", "a-data");
    write_file(rootfs / "usr/bin/app", "app");
    write_file(rootfs / "usr/share/shared/file", "shared");
    write_file(rootfs / "etc/shells", "/bin/sh\n/bin/zsh\n");
    write_file(rootfs / "usr/share/a/edited", "original");

    const auto sha = [&](const std::string &path)
    { return compute_file_sha256(rootfs / path.substr(1)); };

    PackageManifest liba{"blfs:liba", "h1", {}};
    liba.files = {
        {"/usr/lib/liba.so", "file", 1, 0755, 0, 0, sha("/usr/lib/liba.so"), "", false},
        {"/usr/share/a", "dir", 0, 0755, 0, 0, "", "", false},
        {"/usr/share/a/data", "file", 6, 0644, 0, 0, sha("/usr/share/a/data"), "", false},
        {"/usr/share/a/edited", "file", 8, 0644, 0, 0, sha("/usr/share/a/edited"), "", false},
        {"/usr/share/shared/file", "file", 6, 0644, 0, 0, sha("/usr/share/shared/file"), "", false},
        {"/etc/shells", "file", 17, 0644, 0, 0, sha("/etc/shells"), "", true}};
    PackageManifest app{"blfs:app", "h2", {}};
    app.files = {
        {"/usr/bin/app", "file", 3, 0755, 0, 0, sha("/usr/bin/app"), "", false},
        {"/usr/share/shared/file", "file", 6, 0644, 0, 0, sha("/usr/share/shared/file"), "", false}};
    save_package_manifest(liba, package_manifest_path(logs, "blfs:liba"));
    save_package_manifest(app, package_manifest_path(logs, "blfs:app"));

    InstalledDatabase database;
    database.packages["lfs:base"] = record("lfs:base", false);
    database.packages["blfs:liba"] = record("blfs:liba", false, {"lfs:base"});
    database.packages["blfs:app"] = record("blfs:app", true, {"blfs:liba", "lfs:base"});
    save_installed_database(rootfs, database);

    {
        std::ofstream checkpoint(logs / "build-state.json");
        checkpoint << nlohmann::json{
            {"packages", {{"blfs:liba", {{"status", "completed"}}},
                          {"blfs:app", {{"status", "completed"}}}}}}.dump();
    }

    RemovalOptions options;
    options.rootfs_dir = rootfs;
    options.log_dir = logs;

    // Base packages and still-needed dependencies are refused.
    assert(throws([&] { (void)plan_package_removal(database, {"lfs:base"}, options); }));
    assert(throws([&] { (void)plan_package_removal(database, {"blfs:liba"}, options); }));
    assert(throws([&] { (void)plan_package_removal(database, {"blfs:missing"}, options); }));

    // Recursive removal orders dependents first.
    {
        RemovalOptions recursive = options;
        recursive.recursive = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:liba"}, recursive);
        assert((plan.packages == std::vector<std::string>{"blfs:app", "blfs:liba"}));
        assert((plan.cascaded == std::vector<std::string>{"blfs:app"}));
    }

    // Dry run changes nothing.
    {
        RemovalOptions dry = options;
        dry.dry_run = true;
        dry.autoremove = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:app"}, dry);
        assert((plan.orphans == std::vector<std::string>{"blfs:liba"}));
        (void)execute_package_removal(plan, dry);
        assert(fs::exists(rootfs / "usr/bin/app"));
        assert(load_installed_database(rootfs).packages.size() == 3);
    }

    // A file edited after installation must survive removal.
    write_file(rootfs / "usr/share/a/edited", "edited by the user");

    // Removing the explicit app with --autoremove also drops the orphaned library.
    {
        RemovalOptions autoremove = options;
        autoremove.autoremove = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:app"}, autoremove);
        const RemovalResult result = execute_package_removal(plan, autoremove);
        assert((result.removed == std::vector<std::string>{"blfs:app", "blfs:liba"}));
    }
    assert(!fs::exists(rootfs / "usr/bin/app"));
    assert(!fs::exists(rootfs / "usr/lib/liba.so"));
    assert(!fs::exists(rootfs / "usr/share/a/data"));
    assert(!fs::exists(rootfs / "usr/share/shared/file"));
    assert(fs::exists(rootfs / "usr/share/a/edited"));
    assert(fs::exists(rootfs / "etc/shells"));
    assert(fs::exists(rootfs / "usr/lib/libbase.so"));
    assert(!fs::exists(package_manifest_path(logs, "blfs:app")));
    assert(!fs::exists(package_manifest_path(logs, "blfs:liba")));

    const InstalledDatabase remaining = load_installed_database(rootfs);
    assert(remaining.packages.size() == 1 && remaining.packages.count("lfs:base"));
    nlohmann::json checkpoint;
    std::ifstream(logs / "build-state.json") >> checkpoint;
    assert(checkpoint["packages"].empty());

    // Legacy manifests without the preexisting flag still load.
    {
        const nlohmann::json legacy = {{"path", "/x"}, {"type", "file"}, {"size", 1},
                                       {"mode", 420}, {"uid", 0}, {"gid", 0},
                                       {"sha256", ""}, {"symlink_target", ""}};
        assert(!legacy.get<TrackedFile>().preexisting);
    }

    fs::remove_all(root);
    std::cout << "Package removal test passed!\n";
    return 0;
}
