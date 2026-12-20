#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
using alfs::test::require;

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
/// @throws std::runtime_error If a check fails.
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
        write_file(checks_root / "usr/share/no-digest", "installed");
        write_file(checks_root / "usr/share/retargeted", "target A");
        write_file(checks_root / "usr/share/other", "target B");
        fs::create_symlink("retargeted", checks_root / "usr/share/link");
        write_file(checks_root / "usr/share/file-replaced-by-link", "installed");
        fs::create_symlink("other", checks_root / "usr/share/link-replaced-by-file");
        // Owner-unreadable files, as a rootless build leaves a mode 0111 sudo:
        // the unchanged one is verified and removed, the changed one kept.
        write_file(checks_root / "usr/bin/unreadable", "installed");
        write_file(checks_root / "usr/bin/unreadable-edited", "installed");

        const std::string file_digest =
            compute_file_sha256(checks_root / "usr/share/file-replaced-by-link");
        const std::string unreadable_digest =
            compute_file_sha256(checks_root / "usr/bin/unreadable");
        write_file(checks_root / "usr/bin/unreadable-edited", "edited by hand");
        fs::permissions(checks_root / "usr/bin/unreadable", fs::perms::none);
        fs::permissions(checks_root / "usr/bin/unreadable-edited", fs::perms::none);
        fs::remove(checks_root / "usr/share/file-replaced-by-link");
        fs::create_symlink("other", checks_root / "usr/share/file-replaced-by-link");
        fs::remove(checks_root / "usr/share/link-replaced-by-file");
        write_file(checks_root / "usr/share/link-replaced-by-file", "replacement");
        fs::remove(checks_root / "usr/share/link");
        fs::create_symlink("other", checks_root / "usr/share/link");

        PackageManifest verification_manifest;
        verification_manifest.node_id = "test:verification";
        verification_manifest.files = {
            {"/usr/share/no-digest", "file", 9, 0644, 0, 0, "", "", false},
            {"/usr/share/link", "symlink", 0, 0777, 0, 0, "", "retargeted", false},
            {"/usr/share/file-replaced-by-link", "file", 9, 0644, 0, 0, file_digest, "", false},
            {"/usr/share/link-replaced-by-file", "symlink", 0, 0777, 0, 0, "", "other", false},
            {"/usr/bin/unreadable", "file", 9, 0, 0, 0, unreadable_digest, "", false},
            {"/usr/bin/unreadable-edited", "file", 9, 0, 0, 0, unreadable_digest, "", false}};
        require(uninstall_package_manifest(verification_manifest, checks_root) == 1,
                "Only the unchanged owner-unreadable file should be removed");
        require(!fs::exists(fs::symlink_status(checks_root / "usr/bin/unreadable")),
                "An unchanged file its owner cannot read should still be verified and removed");
        require(fs::is_regular_file(checks_root / "usr/bin/unreadable-edited") &&
                    fs::status(checks_root / "usr/bin/unreadable-edited").permissions() ==
                        fs::perms::none,
                "A changed owner-unreadable file should be kept with its mode restored");
        require(fs::is_regular_file(checks_root / "usr/share/no-digest"),
                "A file without a recorded digest cannot be verified and should be kept");
        require(fs::is_symlink(fs::symlink_status(checks_root / "usr/share/link")) &&
                    fs::read_symlink(checks_root / "usr/share/link") == "other",
                "A retargeted symbolic link should be kept");
        require(fs::is_symlink(fs::symlink_status(checks_root / "usr/share/file-replaced-by-link")),
                "A symbolic link that replaced a file should be kept");
        require(fs::is_regular_file(checks_root / "usr/share/link-replaced-by-file"),
                "A file that replaced a symbolic link should be kept");
        fs::permissions(checks_root / "usr/bin/unreadable-edited", fs::perms::owner_all);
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
    require(package_manifest_path(rootfs, "blfs:app") ==
                rootfs / "var/lib/alfs/manifests/blfs-app.json",
            "manifests are stored in the target's var/lib/alfs/manifests");
    require(find_package_manifest(rootfs, logs, "blfs:liba") ==
                legacy_package_manifest_path(logs, "blfs:liba"),
            "a manifest still in the build logs is found there");
    require(load_package_manifests(rootfs, logs).size() == 2,
            "manifests are loaded from the target store and the logs");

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
    require(throws([&] { (void)plan_package_removal(database, {"lfs:base"}, options); }),
            "a base package cannot be removed");
    require(throws([&] { (void)plan_package_removal(database, {"blfs:liba"}, options); }),
            "a dependency an installed package still needs cannot be removed");
    require(throws([&] { (void)plan_package_removal(database, {"blfs:missing"}, options); }),
            "a package that is not installed cannot be removed");

    // Recursive removal orders dependents first.
    {
        RemovalOptions recursive = options;
        recursive.recursive = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:liba"}, recursive);
        require(plan.packages == std::vector<std::string>{"blfs:app", "blfs:liba"},
                "a recursive removal takes the dependents along, dependents first");
        require(plan.cascaded == std::vector<std::string>{"blfs:app"},
                "the dependents taken along are listed as cascaded");
    }

    // Dry run changes nothing.
    {
        RemovalOptions dry = options;
        dry.dry_run = true;
        dry.autoremove = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:app"}, dry);
        require(plan.orphans == std::vector<std::string>{"blfs:liba"},
                "autoremove finds the dependency nothing else needs");
        (void)execute_package_removal(plan, dry);
        require(fs::exists(rootfs / "usr/bin/app"), "a dry run removes no file");
        require(load_installed_database(rootfs).packages.size() == 3,
                "a dry run keeps every package in the database");
    }

    // A file edited after installation must survive removal.
    write_file(rootfs / "usr/share/a/edited", "edited by the user");

    // Removing the explicit app with --autoremove also drops the orphaned library.
    {
        RemovalOptions autoremove = options;
        autoremove.autoremove = true;
        const RemovalPlan plan = plan_package_removal(database, {"blfs:app"}, autoremove);
        const RemovalResult result = execute_package_removal(plan, autoremove);
        require(result.removed == std::vector<std::string>{"blfs:app", "blfs:liba"},
                "autoremove removes the package and its orphaned dependency");
    }
    require(!fs::exists(rootfs / "usr/bin/app"), "the package's program is removed");
    require(!fs::exists(rootfs / "usr/lib/liba.so"), "the dependency's library is removed");
    require(!fs::exists(rootfs / "usr/share/a/data"), "the dependency's data file is removed");
    require(!fs::exists(rootfs / "usr/share/shared/file"),
            "a file the two packages shared is removed with the last of them");
    require(fs::exists(rootfs / "usr/share/a/edited"), "a file edited after installation is kept");
    require(fs::exists(rootfs / "etc/shells"), "a file that existed before the package is kept");
    require(fs::exists(rootfs / "usr/lib/libbase.so"), "the base package's library is kept");
    require(!fs::exists(package_manifest_path(rootfs, "blfs:app")),
            "the removed package's manifest is deleted");
    require(!fs::exists(package_manifest_path(rootfs, "blfs:liba")),
            "the orphan's manifest is deleted from the store");
    require(!fs::exists(legacy_package_manifest_path(logs, "blfs:liba")),
            "the orphan's legacy manifest in the logs is deleted");
    require(load_package_manifests(rootfs, logs).empty(), "no manifest is left");

    const InstalledDatabase remaining = load_installed_database(rootfs);
    require(remaining.packages.size() == 1 && remaining.packages.contains("lfs:base"),
            "only the base package stays installed");
    nlohmann::json checkpoint;
    std::ifstream(logs / "build-state.json") >> checkpoint;
    require(checkpoint["packages"].empty(), "the removed packages leave the checkpoint");

    // Legacy manifests without the preexisting flag still load.
    {
        const nlohmann::json legacy = {
            {"path", "/x"}, {"type", "file"}, {"size", 1},    {"mode", 420},
            {"uid", 0},     {"gid", 0},       {"sha256", ""}, {"symlink_target", ""}};
        require(!legacy.get<TrackedFile>().preexisting,
                "a legacy manifest entry without the flag is not preexisting");
    }

    // A store manifest wins over a stale legacy copy, which migration drops.
    {
        const PackageManifest fresh{.node_id = "blfs:dup", .node_hash = "new", .files = {}};
        const PackageManifest stale{.node_id = "blfs:dup", .node_hash = "old", .files = {}};
        save_package_manifest(fresh, package_manifest_path(rootfs, "blfs:dup"));
        save_package_manifest(stale, legacy_package_manifest_path(logs, "blfs:dup"));
        const PackageManifest moved{.node_id = "blfs:moved", .node_hash = "m", .files = {}};
        save_package_manifest(moved, legacy_package_manifest_path(logs, "blfs:moved"));
        require(load_package_manifests(rootfs, logs).at("blfs:dup").second.node_hash == "new",
                "the store manifest wins over a stale copy in the logs");
        require(migrate_legacy_manifests(rootfs, logs) == 1,
                "migration moves the one manifest left only in the logs");
        require(!fs::exists(legacy_package_manifest_path(logs, "blfs:dup")),
                "migration drops the stale legacy copy");
        require(load_package_manifest(package_manifest_path(rootfs, "blfs:dup")).node_hash == "new",
                "migration keeps the store manifest");
        require(fs::exists(package_manifest_path(rootfs, "blfs:moved")),
                "migration moves the legacy-only manifest into the store");
    }

    // Target modes: a staged target is never the host's /, live mode is only /.
    {
        require(is_host_root_directory("/"), "/ is the host's root directory");
        require(!is_host_root_directory(rootfs),
                "a scratch rootfs is not the host's root directory");
        require(resolve_target_mode(rootfs, false) == TargetMode::Staged,
                "a scratch rootfs is a staged target");
        require(resolve_target_mode("/", true) == TargetMode::Live,
                "/ with --live is the live target");
        require(throws([&] { (void)resolve_target_mode("/", false); }),
                "/ without --live is refused");
        require(throws([&] { (void)resolve_target_mode(rootfs, true); }),
                "--live with a scratch rootfs is refused");
        require(throws([&] { require_live_privileges(1000); }), "live mode needs root");
        require_live_privileges(0);

        // add/remove refuse empty or missing targets instead of bootstrapping them.
        require(require_existing_system(rootfs),
                "a target with an installed database is an existing system");
        const fs::path empty = root / "empty";
        fs::create_directories(empty);
        require(throws([&] { (void)require_existing_system(empty); }),
                "an empty target is not an existing system");
        write_file(empty / "etc/passwd", "root:x:0:0::/root:/bin/bash\n");
        require(!require_existing_system(empty),
                "a target with only /etc/passwd is accepted without a database");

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
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                    "a second exclusive lock on the target is refused");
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
            require(!fs::exists(root / "missing"),
                    "a shared lock on a missing rootfs creates nothing");
        }
    }

    // Live sandboxes keep real root (no user namespace); staged ones are rootless.
    {
        const NamespaceJail staged(rootfs, root / "ownership.tsv");
        const auto staged_args = staged.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        require(std::ranges::find(staged_args, "--unshare-user") != staged_args.end(),
                "a staged sandbox gets its own user namespace");
        const NamespaceJail live("/", {}, "/var/tmp/alfs-sources", true);
        const auto live_args = live.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        require(std::ranges::find(live_args, "--unshare-user") == live_args.end(),
                "a live sandbox gets no user namespace");
        require(std::ranges::find(live_args, "--unshare-all") == live_args.end(),
                "a live sandbox shares the host's namespaces");
        require(std::ranges::find(live_args, "--unshare-net") != live_args.end(),
                "a live sandbox has no network");
        require(
            throws([&] { (void)live.namespace_arguments(alfs::core::ExecContext::HostCrossUser); }),
            "a live sandbox refuses the host-cross context");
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
        require(staged.contains("/usr/bin/tool") && staged.contains("/proc") &&
                    !staged.contains("/proc/1/status") && !staged.contains("/run/lock/x") &&
                    !staged.contains("/var/lib/alfs/installed.json") &&
                    staged.contains("/home/user/notes") && staged.contains("/var/log/messages") &&
                    !staged.contains("/sources/pkg-1.0/configure"),
                "a staged snapshot covers the system but not /proc contents, /run, the database, "
                "or sources");

        const RootfsSnapshot live = take_rootfs_snapshot(tree, sources, snapshot_scope_for(true));
        require(live.contains("/usr/bin/tool") && live.contains("/home") &&
                    !live.contains("/home/user/notes") && !live.contains("/var/log/messages") &&
                    live.contains("/var/log/kea") && live.contains("/var/lib/pkg/state"),
                "a live snapshot leaves out home directories and logs but keeps state directories");
        require(rootfs_used_bytes(tree, sources, snapshot_scope_for(true)) ==
                    fs::file_size(tree / "usr/bin/tool") +
                        fs::file_size(tree / "var/lib/pkg/state"),
                "the live used bytes count only the files in the live scope");
    }

    fs::remove_all(root);
    std::cout << "Package removal test passed!\n";
    return 0;
}
