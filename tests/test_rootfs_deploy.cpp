#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/PendingFile.hpp"
#include "alfs/runner/RootfsDeploy.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace fs = std::filesystem;

namespace
{
/// @brief Writes a text file, creating its directory.
/// @param path File to write.
/// @param text Content.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

/// @brief Reads a whole text file.
/// @param path File to read.
/// @return Content, or empty when missing.
/// @throws None.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Returns the inode of a path.
/// @param path Path to inspect.
/// @return Inode number.
/// @throws None.
ino_t inode_of(const fs::path &path)
{
    struct stat status{};
    ::lstat(path.c_str(), &status);
    return status.st_ino;
}

/// @brief Tells whether a deployment is refused.
/// @param options Deployment settings.
/// @return True when check_deploy_target throws.
/// @throws None.
bool refused(const alfs::runner::DeployOptions &options)
{
    try
    {
        alfs::runner::check_deploy_target(options);
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief Creates a small staged rootfs with the cases a deployment must handle.
/// @param rootfs Directory to fill.
/// @throws std::filesystem::filesystem_error If a file cannot be created.
void make_rootfs(const fs::path &rootfs)
{
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "usr" / "bin" / "tool", "#!/bin/sh\n");
    fs::permissions(rootfs / "usr" / "bin" / "tool",
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec,
                    fs::perm_options::replace);
    fs::create_hard_link(rootfs / "usr" / "bin" / "tool", rootfs / "usr" / "bin" / "tool-alias");
    fs::create_symlink("tool", rootfs / "usr" / "bin" / "tool-link");
    write_file(rootfs / "sources" / "pkg-1.0.tar.xz", "archive");
    write_file(rootfs / "tmp" / "leftover", "temporary");
    write_file(rootfs / "var" / "lib" / "alfs" / "lock", "");
    write_file(rootfs / "var" / "lib" / "alfs" / "installed.json", "{}");
}

/// @brief Checks which rootfs paths stay out of the deployed system.
/// @throws None.
void test_excludes()
{
    using alfs::runner::deploy_excludes;
    assert(deploy_excludes("sources", {}) && deploy_excludes("sources/a.tar", {}));
    assert(!deploy_excludes("tmp", {}) && deploy_excludes("tmp/x", {}));
    assert(deploy_excludes("var/lib/alfs/lock", {}) && deploy_excludes("var/lib/alfs/overlay", {}));
    assert(!deploy_excludes("var/lib/alfs/installed.json", {}) &&
           !deploy_excludes("usr/bin/ls", {}));
    assert(deploy_excludes("var/tmp/alfs-sources/x", "var/tmp/alfs-sources") &&
           !deploy_excludes("var/tmp/other", "var/tmp/alfs-sources"));
}

/// @brief Checks the targets a deployment refuses.
/// @param root Scratch directory.
/// @throws None.
void test_target_checks(const fs::path &root)
{
    alfs::runner::DeployOptions options;
    options.rootfs = root / "rootfs";
    options.target = "/";
    assert(refused(options));
    // Scratch directories are no mount points: by default a plain directory
    // (a forgotten mount) is refused.
    assert(alfs::runner::is_mount_point("/") && !alfs::runner::is_mount_point(root) &&
           !alfs::runner::is_mount_point(root / "missing"));
    if (fs::is_directory("/proc/self"))
        assert(alfs::runner::is_mount_point("/proc"));
    fs::create_directories(root / "unmounted");
    options.target = root / "unmounted";
    assert(refused(options));
    options.require_mount = false;
    assert(!refused(options));
    options.target = root / "rootfs" / "usr";
    assert(refused(options));
    options.target = root / "missing";
    assert(refused(options));
    options.target = root;
    assert(refused(options));
    const fs::path foreign = root / "foreign";
    write_file(foreign / "notes.txt", "data");
    options.target = foreign;
    assert(refused(options));
    options.force = true;
    assert(!refused(options));
    options.force = false;
    const fs::path empty = root / "empty";
    fs::create_directories(empty / "lost+found");
    options.target = empty;
    assert(!refused(options));
}

/// @brief Checks a first deployment, an unchanged one, an update, and removals.
/// @param root Scratch directory.
/// @throws None.
void test_deploy(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path target = root / "target";
    fs::create_directories(target / "lost+found");
    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.require_mount = false;
    options.log_dir = root / "logs";
    options.default_uid = ::getuid();
    options.default_gid = ::getgid();
    write_file(options.log_dir / "ownership-map.tsv", "/etc/passwd\t" + std::to_string(::getuid()) +
                                                          "\t" + std::to_string(::getgid()) + "\n");

    options.dry_run = true;
    const auto preview = alfs::runner::deploy_rootfs(options);
    assert(preview.copied_files == 3 && !fs::exists(target / "etc"));
    options.dry_run = false;

    const auto first = alfs::runner::deploy_rootfs(options);
    assert(first.copied_files == 3 && first.hard_links == 1 && first.links == 1);
    assert(read_file(target / "usr" / "bin" / "tool") == "#!/bin/sh\n");
    assert(inode_of(target / "usr" / "bin" / "tool") ==
           inode_of(target / "usr" / "bin" / "tool-alias"));
    assert(fs::read_symlink(target / "usr" / "bin" / "tool-link") == "tool");
    assert((fs::status(target / "usr" / "bin" / "tool").permissions() & fs::perms::all) ==
           (fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec));
    assert(fs::last_write_time(target / "etc" / "passwd") ==
           fs::last_write_time(rootfs / "etc" / "passwd"));
    assert(!fs::exists(target / "sources") && fs::is_directory(target / "tmp") &&
           !fs::exists(target / "tmp" / "leftover") &&
           !fs::exists(target / "var" / "lib" / "alfs" / "lock") &&
           fs::exists(target / "var" / "lib" / "alfs" / "installed.json"));

    const auto again = alfs::runner::deploy_rootfs(options);
    assert(again.copied_files == 0 && again.unchanged_files == 4 && again.links == 0 &&
           again.created_directories == 0);

    write_file(rootfs / "etc" / "passwd",
               "root:x:0:0::/root:/bin/bash\nldap:x:83:83::/:/bin/false\n");
    fs::remove(rootfs / "var" / "lib" / "alfs" / "installed.json");
    const auto update = alfs::runner::deploy_rootfs(options);
    assert(update.copied_files == 1 && update.removed == 0);
    assert(read_file(target / "etc" / "passwd").find("ldap") != std::string::npos);
    assert(fs::exists(target / "var" / "lib" / "alfs" / "installed.json"));

    options.remove_extra = true;
    const auto removal = alfs::runner::deploy_rootfs(options);
    assert(removal.removed == 1 && !fs::exists(target / "var" / "lib" / "alfs" / "installed.json"));
    assert(fs::is_directory(target / "lost+found"));

    // A path that changed type is replaced.
    fs::remove(rootfs / "usr" / "bin" / "tool-link");
    write_file(rootfs / "usr" / "bin" / "tool-link" / "inner", "now a directory");
    const auto retyped = alfs::runner::deploy_rootfs(options);
    assert(retyped.removed == 1 &&
           read_file(target / "usr" / "bin" / "tool-link" / "inner") == "now a directory");

    // A rootless deploy (as image stages one) reads its own 0000 files, and
    // without owners it never reads ./ownership-map.tsv of the working directory.
    write_file(rootfs / "etc" / "shadow", "root:*:1::::::\n");
    fs::permissions(rootfs / "etc" / "shadow", fs::perms::none, fs::perm_options::replace);
    const fs::path cwd = fs::current_path();
    const fs::path stray = root / "stray-cwd";
    write_file(stray / "ownership-map.tsv", "not\ta valid line\n");
    fs::current_path(stray);
    alfs::runner::DeployOptions plain = options;
    plain.target = root / "plain-target";
    plain.log_dir.clear();
    plain.apply_owners = false;
    fs::create_directories(plain.target);
    const auto copied = alfs::runner::deploy_rootfs(plain);
    fs::current_path(cwd);
    assert(copied.copied_files > 0);
    // The copy keeps mode 0000 too.
    assert(fs::file_size(plain.target / "etc" / "shadow") == 15 &&
           (fs::status(plain.target / "etc" / "shadow").permissions() & fs::perms::all) ==
               fs::perms::none);
    assert((fs::status(rootfs / "etc" / "shadow").permissions() & fs::perms::all) ==
           fs::perms::none);
    fs::permissions(rootfs / "etc" / "shadow", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
}

/// @brief Returns the permission bits of a path.
/// @param path Path to inspect.
/// @return `st_mode & 07777`.
/// @throws None.
unsigned mode_of(const fs::path &path)
{
    struct stat info{};
    ::lstat(path.c_str(), &info);
    return info.st_mode & 07777U;
}

/// @brief Checks set-user-ID bits, extended attributes, unreadable directories, and long names.
/// @param root Scratch directory.
/// @throws None.
void test_deploy_metadata(const fs::path &root)
{
    const fs::path rootfs = root / "meta-rootfs";
    const fs::path target = root / "meta-target";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "usr" / "bin" / "su-tool", "#!/bin/sh\n");
    ::chmod((rootfs / "usr" / "bin" / "su-tool").c_str(), 04755);
    const std::string long_name(250, 'n');
    write_file(rootfs / "usr" / "share" / long_name, "long\n");
    const bool tagged = ::setxattr((rootfs / "usr" / "bin" / "su-tool").c_str(), "user.alfs.tag",
                                   "kept", 4, 0) == 0;
    fs::create_directories(target);

    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.log_dir = root / "meta-logs";
    options.require_mount = false;
    options.default_uid = ::getuid();
    options.default_gid = ::getgid();
    options.force = true;
    (void)alfs::runner::deploy_rootfs(options);
    const fs::path tool = target / "usr" / "bin" / "su-tool";
    assert(mode_of(tool) == 04755);
    assert(read_file(target / "usr" / "share" / long_name) == "long\n");
    if (tagged)
    {
        std::array<char, 8> value{};
        assert(::getxattr(tool.c_str(), "user.alfs.tag", value.data(), value.size()) == 4 &&
               std::string(value.data(), 4) == "kept");
    }

    // chown clears set-user-ID; a redeploy that fixes the owner of an unchanged
    // file must restore the bit even though the modes looked equal before.
    std::vector<gid_t> groups(static_cast<std::size_t>(std::max(::getgroups(0, nullptr), 0)));
    groups.resize(static_cast<std::size_t>(
        std::max(::getgroups(static_cast<int>(groups.size()), groups.data()), 0)));
    const auto other =
        std::ranges::find_if(groups, [](gid_t group) { return group != ::getgid(); });
    if (other != groups.end() && ::lchown(tool.c_str(), ::getuid(), *other) == 0 &&
        ::chmod(tool.c_str(), 04755) == 0 && mode_of(tool) == 04755)
    {
        const auto redeploy = alfs::runner::deploy_rootfs(options);
        assert(redeploy.copied_files == 0);
        struct stat info{};
        ::lstat(tool.c_str(), &info);
        assert(info.st_gid == ::getgid());
        assert(mode_of(tool) == 04755);
    }
    else
    {
        alfs::test::skip_check("set-user-ID redeploy check needs a supplementary group");
    }

    // An unreadable rootfs directory must fail the deployment, not empty the
    // matching target directory under --delete.
    write_file(rootfs / "opt" / "secret" / "data", "secret\n");
    (void)alfs::runner::deploy_rootfs(options);
    assert(fs::exists(target / "opt" / "secret" / "data"));
    if (::geteuid() != 0)
    {
        ::chmod((rootfs / "opt" / "secret").c_str(), 0);
        options.remove_extra = true;
        bool failed = false;
        try
        {
            (void)alfs::runner::deploy_rootfs(options);
        }
        catch (const std::runtime_error &)
        {
            failed = true;
        }
        ::chmod((rootfs / "opt" / "secret").c_str(), 0755);
        assert(failed);
        assert(fs::exists(target / "opt" / "secret" / "data"));
    }
}
/// @brief Checks that a dry run counts what the real run then does when a directory replaces
/// another type.
///
/// @details The real run removes a target symbolic link or file before it
/// creates the directory; a dry run removes nothing, so it must not look
/// through the link (here at a directory holding the same file and an extra
/// one) or into the file.
///
/// @param root Scratch directory.
/// @throws None.
void test_dry_run_replacements(const fs::path &root)
{
    const fs::path rootfs = root / "retype-rootfs";
    const fs::path target = root / "retype-target";
    const fs::path elsewhere = root / "retype-elsewhere";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "data" / "inner", "same\n");
    write_file(rootfs / "data" / "sub" / "x", "x\n");
    write_file(rootfs / "plain" / "inner", "now a directory\n");
    // Behind the link: the same file with the same time, and an extra one.
    write_file(elsewhere / "inner", "same\n");
    fs::last_write_time(elsewhere / "inner", fs::last_write_time(rootfs / "data" / "inner"));
    write_file(elsewhere / "sub" / "x", "x\n");
    fs::last_write_time(elsewhere / "sub" / "x",
                        fs::last_write_time(rootfs / "data" / "sub" / "x"));
    write_file(elsewhere / "sub" / "extra", "not deployed\n");
    write_file(target / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    fs::create_directory_symlink(elsewhere, target / "data");
    write_file(target / "plain", "a file\n");

    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.require_mount = false;
    options.apply_owners = false;
    options.remove_extra = true;
    options.dry_run = true;
    const auto preview = alfs::runner::deploy_rootfs(options);
    assert(fs::is_symlink(target / "data") && fs::is_regular_file(target / "plain"));
    options.dry_run = false;
    const auto result = alfs::runner::deploy_rootfs(options);
    assert(fs::is_directory(target / "data") && !fs::is_symlink(target / "data") &&
           fs::exists(elsewhere / "sub" / "extra"));
    assert(result.copied_files == 4 && result.removed == 2 && result.created_directories == 3);
    assert(preview.copied_files == result.copied_files &&
           preview.unchanged_files == result.unchanged_files && preview.removed == result.removed &&
           preview.created_directories == result.created_directories);
}

/// @brief Checks unique temporary names, ownership-scoped cleanup, and legacy name collisions.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check or deployment fails.
void test_temporary_collisions(const fs::path &root)
{
    const fs::path rootfs = root / "collision-rootfs";
    const fs::path target = root / "collision-target";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / ".alfs-deploy-foo", "deployed before foo\n");
    write_file(rootfs / "foo", "first payload\n");
    fs::create_directories(target);

    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.require_mount = false;
    options.apply_owners = false;
    options.force = true;
    (void)alfs::runner::deploy_rootfs(options);
    alfs::test::require(read_file(target / "foo") == "first payload\n" &&
                            read_file(target / ".alfs-deploy-foo") == "deployed before foo\n",
                        "deploying foo must not remove the earlier .alfs-deploy-foo copy");

    // The old temporary name is also a legitimate pre-existing destination
    // file when the rootfs no longer contains that name.
    fs::remove(rootfs / ".alfs-deploy-foo");
    write_file(target / ".alfs-deploy-foo", "keep this destination file\n");
    write_file(rootfs / "foo", "a replacement with a different size\n");
    (void)alfs::runner::deploy_rootfs(options);
    alfs::test::require(read_file(target / ".alfs-deploy-foo") == "keep this destination file\n" &&
                            read_file(target / "foo") == "a replacement with a different size\n",
                        "a temporary copy must not unlink a legitimate destination namesake");
    for (const auto &entry : fs::directory_iterator(target))
    {
        const std::string name = entry.path().filename().string();
        alfs::test::require(!name.starts_with(".alfs-deploy-") || name == ".alfs-deploy-foo",
                            "a deployment left a temporary file behind: " + name);
    }

    const fs::path destination = root / "pending" / "output";
    fs::create_directories(destination.parent_path());
    fs::path first_path;
    fs::path second_path;
    {
        const alfs::runner::PendingFile first(destination, ".alfs-deploy-");
        const alfs::runner::PendingFile second(destination, ".alfs-deploy-");
        first_path = first.path();
        second_path = second.path();
        alfs::test::require(first_path != second_path && fs::exists(first_path) &&
                                fs::exists(second_path),
                            "simultaneous temporary files need unique, exclusively created names");
    }
    alfs::test::require(!fs::exists(first_path) && !fs::exists(second_path),
                        "destroying pending files removes their own temporary names");

    fs::path replacement;
    {
        const alfs::runner::PendingFile pending(destination, ".alfs-deploy-");
        replacement = pending.path();
        alfs::test::require(::unlink(replacement.c_str()) == 0,
                            "the test must replace the pending inode");
        write_file(replacement, "someone else's file\n");
    }
    alfs::test::require(read_file(replacement) == "someone else's file\n",
                        "cleanup must not unlink a replacement for the owned inode");
}

/// @brief Runs the deploy CLI against a scratch source and destination.
/// @param rootfs Staged rootfs path.
/// @param target Deployment destination.
/// @param logs Directory containing the ownership map.
/// @return Child exit status and captured output.
/// @throws std::runtime_error If the subprocess cannot be run and reaped.
alfs::core::SubprocessResult run_deploy_command(const fs::path &rootfs, const fs::path &target,
                                                const fs::path &logs)
{
    alfs::core::SubprocessRequest request;
    request.argv = {ALFS_BUILDER_PATH, "deploy", "--rootfs",    rootfs.string(),     "--to",
                    target.string(),   "--logs", logs.string(), "--allow-unmounted", "--force",
                    "--dry-run"};
    request.timeout = std::chrono::seconds(30);
    return alfs::core::run_subprocess(request);
}

/// @brief Checks that a concurrent command cannot deploy into a locked destination.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check or subprocess fails.
void test_concurrent_deploy(const fs::path &root)
{
    const fs::path rootfs = root / "locked-rootfs";
    const fs::path target = root / "locked-target";
    const fs::path logs = root / "locked-logs";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(logs / "ownership-map.tsv", "");
    fs::create_directories(target);

    {
        const alfs::runner::TargetLock destination_lock(target,
                                                        alfs::runner::TargetLockMode::Exclusive);
        const auto locked = run_deploy_command(rootfs, target, logs);
        alfs::test::require(locked.exit_code != 0,
                            "a concurrent deployment must refuse a locked destination");
        alfs::test::require(locked.output.find("Another alfs-builder process") != std::string::npos,
                            "the destination lock conflict must be reported: " + locked.output);
    }

    const auto unlocked = run_deploy_command(rootfs, target, logs);
    alfs::test::require(unlocked.exit_code == 0,
                        "the same deployment succeeds after the destination lock is released: " +
                            unlocked.output);
    alfs::test::require(!fs::exists(target / "etc"), "the dry run wrote to the destination");

    const fs::path missing = root / "missing-target";
    const auto refused = run_deploy_command(rootfs, missing, logs);
    alfs::test::require(refused.exit_code != 0 && !fs::exists(missing),
                        "taking the destination lock must not create a missing target");
}

/// @brief Writes a short control file such as `/proc/self/uid_map`.
/// @param path File to write.
/// @param text Content.
/// @return True when the whole text was written.
/// @throws None.
bool write_control(const fs::path &path, const std::string &text)
{
    std::ofstream output(path);
    output << text;
    output.flush();
    return output.good();
}

/// @brief Enters a new user and mount namespace in which tmpfs and bind mounts can be made.
/// @return True when mounting is possible.
/// @throws None.
bool enter_mount_namespace()
{
    const uid_t uid = ::geteuid();
    const gid_t gid = ::getegid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
        return false;
    // gid_map needs setgroups denied; a failure there shows up in gid_map.
    (void)write_control("/proc/self/setgroups", "deny");
    return write_control("/proc/self/uid_map",
                         std::to_string(uid) + " " + std::to_string(uid) + " 1\n") &&
           write_control("/proc/self/gid_map",
                         std::to_string(gid) + " " + std::to_string(gid) + " 1\n") &&
           ::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0;
}

/// @brief Mounts an empty tmpfs.
/// @param path Existing directory to mount on.
/// @throws None.
void mount_tmpfs(const fs::path &path)
{
    fs::create_directories(path);
    const int status = ::mount("tmpfs", path.c_str(), "tmpfs", 0, "mode=0755");
    assert(status == 0);
}

/// @brief Tells whether a deployment fails.
/// @param options Deployment settings.
/// @return True when deploy_rootfs throws.
/// @throws None.
bool deploy_fails(const alfs::runner::DeployOptions &options)
{
    try
    {
        (void)alfs::runner::deploy_rootfs(options);
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief Runs the mount boundary checks; called in a private mount namespace.
/// @param root Scratch directory.
/// @throws None.
void check_mount_boundaries(const fs::path &root)
{
    const fs::path rootfs = root / "mount-rootfs";
    const fs::path target = root / "mount-target";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "boot" / "vmlinuz", "kernel");
    fs::create_directories(rootfs / "home");
    fs::create_directories(target);

    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.apply_owners = false;
    options.remove_extra = true;
    // An unmounted target is refused; a mounted partition is accepted.
    assert(refused(options));
    mount_tmpfs(target);
    assert(alfs::runner::is_mount_point(target) && !refused(options));
    (void)alfs::runner::deploy_rootfs(options);

    // An ESP the rootfs does not know, a separate /home (a bind mount of the
    // same file system, which only statx tells apart), a disk mounted below an
    // extra directory, and an extra directory with no mount at all.
    mount_tmpfs(target / "boot" / "efi");
    write_file(target / "boot" / "efi" / "EFI" / "BOOT" / "BOOTX64.EFI", "loader");
    write_file(target / "home" / "alice" / "notes", "user data");
    const int bound =
        ::mount((target / "home").c_str(), (target / "home").c_str(), nullptr, MS_BIND, nullptr);
    assert(bound == 0);
    mount_tmpfs(target / "mnt" / "extra" / "disk");
    write_file(target / "mnt" / "extra" / "disk" / "file", "other disk");
    write_file(target / "old-stuff" / "file", "stale");
    const auto kept = [](const alfs::runner::DeployResult &result)
    {
        std::vector<std::string> mounts = result.kept_mounts;
        std::ranges::sort(mounts);
        return mounts == std::vector<std::string>{"/boot/efi", "/home", "/mnt/extra/disk"};
    };

    options.dry_run = true;
    const auto preview = alfs::runner::deploy_rootfs(options);
    assert(preview.removed == 1 && kept(preview) && fs::exists(target / "old-stuff"));
    options.dry_run = false;
    const auto result = alfs::runner::deploy_rootfs(options);
    assert(result.removed == 1 && kept(result) && !fs::exists(target / "old-stuff"));
    assert(read_file(target / "boot" / "efi" / "EFI" / "BOOT" / "BOOTX64.EFI") == "loader");
    assert(read_file(target / "home" / "alice" / "notes") == "user data");
    assert(read_file(target / "mnt" / "extra" / "disk" / "file") == "other disk");
    assert(read_file(target / "boot" / "vmlinuz") == "kernel");

    // A mounted directory the rootfs now has as a file stops the deployment
    // instead of being emptied.
    mount_tmpfs(target / "srv");
    write_file(target / "srv" / "data", "served");
    write_file(rootfs / "srv", "now a file");
    options.dry_run = true;
    assert(deploy_fails(options));
    options.dry_run = false;
    assert(deploy_fails(options));
    assert(read_file(target / "srv" / "data") == "served");
}

/// @brief Checks that a deployment never removes anything on another mounted file system.
///
/// @details Runs in a child process with its own user and mount namespace;
/// skipped where unprivileged user namespaces are not allowed.
///
/// @param root Scratch directory.
/// @throws None.
void test_mount_boundaries(const fs::path &root)
{
    std::cout.flush();
    const pid_t child = ::fork();
    assert(child >= 0);
    if (child == 0)
    {
        if (!enter_mount_namespace())
            ::_exit(77);
        check_mount_boundaries(root);
        std::cout.flush();
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0)
        assert(errno == EINTR);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
    {
        alfs::test::skip_check("mount boundary checks need an unprivileged mount namespace");
        return;
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
} // namespace

/// @brief Verifies deploying a staged rootfs onto a mounted target.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    const fs::path root = alfs::test::make_temp_dir("alfs-test-deploy");
    make_rootfs(root / "rootfs");
    test_excludes();
    test_target_checks(root);
    test_deploy(root);
    test_deploy_metadata(root);
    test_dry_run_replacements(root);
    test_temporary_collisions(root);
    test_concurrent_deploy(root);
    test_mount_boundaries(root);
    fs::remove_all(root);
    std::cout << "All rootfs deploy tests passed!\n";
    return 0;
}
