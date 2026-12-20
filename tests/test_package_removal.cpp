#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "TestTempDir.hpp"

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
    const fs::path root = alfs::test::make_temp_dir("alfs-next-removal");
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
    {
        return compute_file_sha256(rootfs / path.substr(1));
    };

    // Uninstall must preserve entries it cannot verify, or which no longer
    // have the type or symlink target recorded by the package.
    {
        const fs::path checks_root = root / "verification-rootfs";
        write_file(checks_root / "usr/share/unreadable", "installed");
        write_file(checks_root / "usr/share/retargeted", "target A");
        write_file(checks_root / "usr/share/other", "target B");
        fs::create_symlink("retargeted", checks_root / "usr/share/link");
        write_file(checks_root / "usr/share/file-replaced-by-link", "installed");
        fs::create_symlink("other", checks_root / "usr/share/link-replaced-by-file");

        const std::string installed_digest =
            compute_file_sha256(checks_root / "usr/share/unreadable");
        const std::string file_digest =
            compute_file_sha256(checks_root / "usr/share/file-replaced-by-link");
        fs::permissions(checks_root / "usr/share/unreadable", fs::perms::none);
        fs::remove(checks_root / "usr/share/file-replaced-by-link");
        fs::create_symlink("other", checks_root / "usr/share/file-replaced-by-link");
        fs::remove(checks_root / "usr/share/link-replaced-by-file");
        write_file(checks_root / "usr/share/link-replaced-by-file", "replacement");
        fs::remove(checks_root / "usr/share/link");
        fs::create_symlink("other", checks_root / "usr/share/link");
        const std::ifstream readability_probe(checks_root / "usr/share/unreadable");
        const bool can_read_permissionless_file = static_cast<bool>(readability_probe);

        PackageManifest verification_manifest;
        verification_manifest.node_id = "test:verification";
        verification_manifest.files = {
            {"/usr/share/link", "symlink", 0, 0777, 0, 0, "", "retargeted", false},
            {"/usr/share/file-replaced-by-link", "file", 8, 0644, 0, 0, file_digest, "", false},
            {"/usr/share/link-replaced-by-file", "symlink", 0, 0777, 0, 0, "", "other", false}};
        if (!can_read_permissionless_file)
            verification_manifest.files.push_back(
                {"/usr/share/unreadable", "file", 8, 0644, 0, 0, installed_digest, "", false});
        assert(uninstall_package_manifest(verification_manifest, checks_root) == 0);
        if (!can_read_permissionless_file)
            assert(fs::exists(checks_root / "usr/share/unreadable"));
        fs::permissions(checks_root / "usr/share/unreadable", fs::perms::owner_all);
        assert(fs::is_symlink(fs::symlink_status(checks_root / "usr/share/link")));
        assert(fs::read_symlink(checks_root / "usr/share/link") == "other");
        assert(fs::is_symlink(fs::symlink_status(checks_root / "usr/share/file-replaced-by-link")));
        assert(fs::is_regular_file(checks_root / "usr/share/link-replaced-by-file"));
    }

    PackageManifest liba{.node_id = "blfs:liba", .node_hash = "h1", .files = {}};
    liba.files = {
        {"/usr/lib/liba.so", "file", 1, 0755, 0, 0, sha("/usr/lib/liba.so"), "", false},
        {"/usr/share/a", "dir", 0, 0755, 0, 0, "", "", false},
        {"/usr/share/a/data", "file", 6, 0644, 0, 0, sha("/usr/share/a/data"), "", false},
        {"/usr/share/a/edited", "file", 8, 0644, 0, 0, sha("/usr/share/a/edited"), "", false},
        {"/usr/share/shared/file", "file", 6, 0644, 0, 0, sha("/usr/share/shared/file"), "", false},
        {"/etc/shells", "file", 17, 0644, 0, 0, sha("/etc/shells"), "", true}};
    PackageManifest app{.node_id = "blfs:app", .node_hash = "h2", .files = {}};
    app.files = {{"/usr/bin/app", "file", 3, 0755, 0, 0, sha("/usr/bin/app"), "", false},
                 {"/usr/share/shared/file", "file", 6, 0644, 0, 0, sha("/usr/share/shared/file"),
                  "", false}};
    // liba still sits where older releases kept manifests (the build logs);
    // app is already in the in-target store next to installed.json.
    save_package_manifest(liba, legacy_package_manifest_path(logs, "blfs:liba"));
    save_package_manifest(app, package_manifest_path(rootfs, "blfs:app"));
    assert(package_manifest_path(rootfs, "blfs:app") ==
           rootfs / "var/lib/alfs/manifests/blfs-app.json");
    assert(find_package_manifest(rootfs, logs, "blfs:liba") ==
           legacy_package_manifest_path(logs, "blfs:liba"));
    assert(load_package_manifests(rootfs, logs).size() == 2);

    InstalledDatabase database;
    database.packages["lfs:base"] = record("lfs:base", false);
    database.packages["blfs:liba"] = record("blfs:liba", false, {"lfs:base"});
    database.packages["blfs:app"] = record("blfs:app", true, {"blfs:liba", "lfs:base"});
    save_installed_database(rootfs, database);

    {
        std::ofstream checkpoint(logs / "build-state.json");
        checkpoint << nlohmann::json{{"packages",
                                      {{"blfs:liba", {{"status", "completed"}}},
                                       {"blfs:app", {{"status", "completed"}}}}}}
                          .dump();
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
    assert(!fs::exists(package_manifest_path(rootfs, "blfs:app")));
    assert(!fs::exists(package_manifest_path(rootfs, "blfs:liba")));
    assert(!fs::exists(legacy_package_manifest_path(logs, "blfs:liba")));
    assert(load_package_manifests(rootfs, logs).empty());

    const InstalledDatabase remaining = load_installed_database(rootfs);
    assert(remaining.packages.size() == 1 && remaining.packages.contains("lfs:base"));
    nlohmann::json checkpoint;
    std::ifstream(logs / "build-state.json") >> checkpoint;
    assert(checkpoint["packages"].empty());

    // Legacy manifests without the preexisting flag still load.
    {
        const nlohmann::json legacy = {
            {"path", "/x"}, {"type", "file"}, {"size", 1},    {"mode", 420},
            {"uid", 0},     {"gid", 0},       {"sha256", ""}, {"symlink_target", ""}};
        assert(!legacy.get<TrackedFile>().preexisting);
    }

    // A store manifest wins over a stale legacy copy, which migration drops.
    {
        const PackageManifest fresh{.node_id = "blfs:dup", .node_hash = "new", .files = {}};
        const PackageManifest stale{.node_id = "blfs:dup", .node_hash = "old", .files = {}};
        save_package_manifest(fresh, package_manifest_path(rootfs, "blfs:dup"));
        save_package_manifest(stale, legacy_package_manifest_path(logs, "blfs:dup"));
        const PackageManifest moved{.node_id = "blfs:moved", .node_hash = "m", .files = {}};
        save_package_manifest(moved, legacy_package_manifest_path(logs, "blfs:moved"));
        assert(load_package_manifests(rootfs, logs).at("blfs:dup").second.node_hash == "new");
        assert(migrate_legacy_manifests(rootfs, logs) == 1);
        assert(!fs::exists(legacy_package_manifest_path(logs, "blfs:dup")));
        assert(load_package_manifest(package_manifest_path(rootfs, "blfs:dup")).node_hash == "new");
        assert(fs::exists(package_manifest_path(rootfs, "blfs:moved")));
    }

    // Target modes: a staged target is never the host's /, live mode is only /.
    {
        assert(is_host_root_directory("/"));
        assert(!is_host_root_directory(rootfs));
        assert(resolve_target_mode(rootfs, false) == TargetMode::Staged);
        assert(resolve_target_mode("/", true) == TargetMode::Live);
        assert(throws([&] { (void)resolve_target_mode("/", false); }));
        assert(throws([&] { (void)resolve_target_mode(rootfs, true); }));
        assert(throws([&] { require_live_privileges(1000); }));
        require_live_privileges(0);

        // add/remove refuse empty or missing targets instead of bootstrapping them.
        assert(require_existing_system(rootfs));
        const fs::path empty = root / "empty";
        fs::create_directories(empty);
        assert(throws([&] { (void)require_existing_system(empty); }));
        write_file(empty / "etc/passwd", "root:x:0:0::/root:/bin/bash\n");
        assert(!require_existing_system(empty));

        // One process at a time per target.
        {
            const TargetLock first(rootfs);
            // The lock is on the rootfs directory itself: a build step that
            // removes or replaces anything below it cannot release it.
            const fs::path state = rootfs / "var/lib/alfs";
            const fs::path moved = root / "state-moved";
            fs::rename(state, moved);
            fs::create_directories(state);
            const pid_t child = fork();
            if (child == 0)
            {
                bool refused = false;
                try
                {
                    const TargetLock second(rootfs);
                }
                catch (const std::runtime_error &)
                {
                    refused = true;
                }
                _exit(refused ? 0 : 1);
            }
            int status = 0;
            waitpid(child, &status, 0);
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
            fs::remove_all(state);
            fs::rename(moved, state);
        }
        {
            const TargetLock again(rootfs);
        }
        // Readers share the lock with each other.
        {
            const TargetLock reader(rootfs, TargetLockMode::Shared);
            const TargetLock other(rootfs, TargetLockMode::Shared);
        }
        // A shared lock on a missing rootfs creates nothing.
        {
            const TargetLock reader(root / "missing", TargetLockMode::Shared);
            assert(!fs::exists(root / "missing"));
        }
    }

    // Live sandboxes keep real root (no user namespace); staged ones are rootless.
    {
        const NamespaceJail staged(rootfs, root / "ownership.tsv");
        const auto staged_args = staged.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        assert(std::ranges::find(staged_args, "--unshare-user") != staged_args.end());
        const NamespaceJail live("/", {}, "/var/tmp/alfs-sources", true);
        const auto live_args = live.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        assert(std::ranges::find(live_args, "--unshare-user") == live_args.end());
        assert(std::ranges::find(live_args, "--unshare-all") == live_args.end());
        assert(std::ranges::find(live_args, "--unshare-net") != live_args.end());
        assert(throws([&]
                      { (void)live.namespace_arguments(alfs::core::ExecContext::HostCrossUser); }));
    }

    // File tracking scope: pseudo/scratch trees and alfs state are never
    // tracked; a live system also skips user data and records only
    // directories below volatile trees such as /var/log.
    {
        const fs::path tree = root / "scope";
        write_file(tree / "usr/bin/tool", "t");
        write_file(tree / "proc/1/status", "x");
        write_file(tree / "run/lock/x", "x");
        write_file(tree / "var/lib/alfs/installed.json", "{}");
        write_file(tree / "home/user/notes", "n");
        write_file(tree / "var/log/messages", "log");
        fs::create_directories(tree / "var/log/kea");
        write_file(tree / "var/lib/pkg/state", "s");
        const fs::path sources = tree / "sources";
        write_file(sources / "pkg-1.0/configure", "c");

        const RootfsSnapshot staged = take_rootfs_snapshot(tree, sources);
        assert(staged.contains("/usr/bin/tool") && staged.contains("/proc") &&
               !staged.contains("/proc/1/status") && !staged.contains("/run/lock/x") &&
               !staged.contains("/var/lib/alfs/installed.json") &&
               staged.contains("/home/user/notes") && staged.contains("/var/log/messages") &&
               !staged.contains("/sources/pkg-1.0/configure"));

        const RootfsSnapshot live = take_rootfs_snapshot(tree, sources, snapshot_scope_for(true));
        assert(live.contains("/usr/bin/tool") && live.contains("/home") &&
               !live.contains("/home/user/notes") && !live.contains("/var/log/messages") &&
               live.contains("/var/log/kea") && live.contains("/var/lib/pkg/state"));
        assert(rootfs_used_bytes(tree, sources, snapshot_scope_for(true)) ==
               fs::file_size(tree / "usr/bin/tool") + fs::file_size(tree / "var/lib/pkg/state"));
    }

    fs::remove_all(root);
    std::cout << "Package removal test passed!\n";
    return 0;
}
