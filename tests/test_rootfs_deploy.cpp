#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PendingFile.hpp"
#include "alfs/runner/RootfsDeploy.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <grp.h>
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
using alfs::test::require;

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

/// @brief Returns the file system device a path lies on.
/// @param path Path to inspect.
/// @return `st_dev`, 0 for a missing path.
/// @throws None.
dev_t device_of(const fs::path &path)
{
    struct stat status{};
    ::lstat(path.c_str(), &status);
    return status.st_dev;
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
/// @throws std::runtime_error If a check fails.
void test_excludes()
{
    using alfs::runner::deploy_excludes;
    require(deploy_excludes("sources", {}) && deploy_excludes("sources/a.tar", {}),
            "sources and everything below it are excluded");
    require(!deploy_excludes("tmp", {}) && deploy_excludes("tmp/x", {}),
            "tmp itself is deployed but not its contents");
    require(deploy_excludes("var/lib/alfs/lock", {}) && deploy_excludes("var/lib/alfs/overlay", {}),
            "the build lock and the overlay state are excluded");
    require(!deploy_excludes("var/lib/alfs/installed.json", {}) &&
                !deploy_excludes("usr/bin/ls", {}),
            "the installed database and system files are deployed");
    require(deploy_excludes("var/tmp/alfs-sources/x", "var/tmp/alfs-sources") &&
                !deploy_excludes("var/tmp/other", "var/tmp/alfs-sources"),
            "a configured sources directory is excluded, other paths not");
}

/// @brief Checks the targets a deployment refuses.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_target_checks(const fs::path &root)
{
    alfs::runner::DeployOptions options;
    options.rootfs = root / "rootfs";
    options.target = "/";
    require(refused(options), "the host's / is refused");
    // Scratch directories are no mount points: by default a plain directory
    // (a forgotten mount) is refused.
    require(alfs::runner::is_mount_point("/") && !alfs::runner::is_mount_point(root) &&
                !alfs::runner::is_mount_point(root / "missing"),
            "/ is a mount point, a scratch directory and a missing path are not");
    if (fs::is_directory("/proc/self"))
        require(alfs::runner::is_mount_point("/proc"), "/proc is a mount point");
    fs::create_directories(root / "unmounted");
    options.target = root / "unmounted";
    require(refused(options), "a target that is no mount point is refused");
    options.require_mount = false;
    require(!refused(options), "without require_mount a plain directory is accepted");
    options.target = root / "rootfs" / "usr";
    require(refused(options), "a target inside the rootfs is refused");
    options.target = root / "missing";
    require(refused(options), "a missing target is refused");
    options.target = root;
    require(refused(options), "a target around the rootfs is refused");
    const fs::path foreign = root / "foreign";
    write_file(foreign / "notes.txt", "data");
    options.target = foreign;
    require(refused(options), "a non-empty target without a system is refused");
    options.force = true;
    require(!refused(options), "force accepts a non-empty target");
    options.force = false;
    const fs::path empty = root / "empty";
    fs::create_directories(empty / "lost+found");
    options.target = empty;
    require(!refused(options), "a target holding only lost+found counts as empty");
}

/// @brief Checks a first deployment, an unchanged one, an update, and removals.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check fails.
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
    require(preview.copied_files == 3 && !fs::exists(target / "etc"),
            "a dry run counts the files and writes nothing");
    // A dry run writes nothing, so it has no file system to flush.
    require(preview.flushed_filesystems.empty(), "a dry run flushes no file system");
    options.dry_run = false;

    const auto first = alfs::runner::deploy_rootfs(options);
    require(first.copied_files == 3 && first.hard_links == 1 && first.links == 1,
            "the first deployment copies the files, the hard link, and the symbolic link");
    // Everything landed on the target's own file system, the only one flushed.
    require(first.flushed_filesystems == std::vector<std::string>{"/"},
            "the first deployment flushes the target's own file system");
    require(read_file(target / "usr" / "bin" / "tool") == "#!/bin/sh\n",
            "a deployed file keeps its contents");
    require(inode_of(target / "usr" / "bin" / "tool") ==
                inode_of(target / "usr" / "bin" / "tool-alias"),
            "a hard link stays a hard link");
    require(fs::read_symlink(target / "usr" / "bin" / "tool-link") == "tool",
            "a symbolic link keeps its target");
    require((fs::status(target / "usr" / "bin" / "tool").permissions() & fs::perms::all) ==
                (fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec),
            "a deployed file keeps its mode");
    require(fs::last_write_time(target / "etc" / "passwd") ==
                fs::last_write_time(rootfs / "etc" / "passwd"),
            "a deployed file keeps its modification time");
    require(!fs::exists(target / "sources") && fs::is_directory(target / "tmp") &&
                !fs::exists(target / "tmp" / "leftover") &&
                !fs::exists(target / "var" / "lib" / "alfs" / "lock") &&
                fs::exists(target / "var" / "lib" / "alfs" / "installed.json"),
            "sources, tmp contents, and the lock stay out while the database is deployed");

    const auto again = alfs::runner::deploy_rootfs(options);
    require(again.copied_files == 0 && again.unchanged_files == 4 && again.links == 0 &&
                again.created_directories == 0,
            "an unchanged rerun copies nothing");

    write_file(rootfs / "etc" / "passwd",
               "root:x:0:0::/root:/bin/bash\nldap:x:83:83::/:/bin/false\n");
    fs::remove(rootfs / "var" / "lib" / "alfs" / "installed.json");
    const auto update = alfs::runner::deploy_rootfs(options);
    require(update.copied_files == 1 && update.removed == 0,
            "an update copies only the changed file and removes nothing without --delete");
    require(read_file(target / "etc" / "passwd").find("ldap") != std::string::npos,
            "the changed file is updated");
    require(fs::exists(target / "var" / "lib" / "alfs" / "installed.json"),
            "a file gone from the rootfs stays without --delete");

    options.remove_extra = true;
    const auto removal = alfs::runner::deploy_rootfs(options);
    require(removal.removed == 1 && !fs::exists(target / "var" / "lib" / "alfs" / "installed.json"),
            "--delete removes the file gone from the rootfs");
    require(fs::is_directory(target / "lost+found"), "--delete keeps lost+found");

    // A path that changed type is replaced.
    fs::remove(rootfs / "usr" / "bin" / "tool-link");
    write_file(rootfs / "usr" / "bin" / "tool-link" / "inner", "now a directory");
    const auto retyped = alfs::runner::deploy_rootfs(options);
    require(retyped.removed == 1 &&
                read_file(target / "usr" / "bin" / "tool-link" / "inner") == "now a directory",
            "a path that changed from a link to a directory is replaced");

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
    require(copied.copied_files > 0, "a rootless deployment copies files");
    // The copy keeps mode 0000 too.
    require(fs::file_size(plain.target / "etc" / "shadow") == 15 &&
                (fs::status(plain.target / "etc" / "shadow").permissions() & fs::perms::all) ==
                    fs::perms::none,
            "a 0000 file is copied whole and keeps mode 0000");
    require((fs::status(rootfs / "etc" / "shadow").permissions() & fs::perms::all) ==
                fs::perms::none,
            "the rootfs file keeps mode 0000");
    fs::permissions(rootfs / "etc" / "shadow", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
}

/// @brief Returns the message of the error a deployment throws.
/// @param options Deployment settings.
/// @return The message, empty when the deployment succeeds.
/// @throws None beyond those of other exception types.
std::string deploy_error(const alfs::runner::DeployOptions &options)
{
    try
    {
        (void)alfs::runner::deploy_rootfs(options);
    }
    catch (const std::runtime_error &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Checks that a deployment refuses logs that cannot give the build's recorded owners.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_missing_ownership_logs(const fs::path &root)
{
    const fs::path rootfs = root / "owned-rootfs";
    const fs::path logs = root / "owned-logs";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "var" / "lib" / "alfs" / "installed.json", "{}");
    fs::create_directories(root / "owned-target");
    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = root / "owned-target";
    options.log_dir = logs;
    options.require_mount = false;
    options.dry_run = true;
    options.default_uid = ::getuid();
    options.default_gid = ::getgid();

    // The default ./logs of another working directory holds nothing of the build.
    const std::string refusal = deploy_error(options);
    require(refusal.find(logs.string() + " holds no ownership-map.tsv and no build-state.json") !=
                    std::string::npos &&
                refusal.find("--logs") != std::string::npos,
            "a rootfs alfs-next built is not deployed without the owners its build recorded");

    // A rootfs with its own ownership map needs no logs, and a map in the logs is not read.
    const fs::path own_map = rootfs / "var" / "lib" / "alfs" / "ownership-map.tsv";
    write_file(own_map, "/etc/passwd\t0\t0\n");
    require(deploy_error(options).empty(), "a rootfs with its own ownership map needs no logs");
    write_file(logs / "ownership-map.tsv", "not\ta valid line\n");
    require(deploy_error(options).empty(), "the rootfs's own map is read, not the logs' map");
    fs::remove(logs / "ownership-map.tsv");
    write_file(own_map, "not\ta valid line\n");
    require(deploy_error(options).find("Malformed ownership map row 1 in " + own_map.string()) !=
                std::string::npos,
            "a malformed row of the rootfs's map is reported with the map's path");
    fs::remove(own_map);

    // The logs of a build whose chroot steps recorded no owner, or an empty map.
    write_file(logs / "build-state.json", "{}");
    require(deploy_error(options).empty(), "the logs of a build without a map are accepted");
    fs::remove(logs / "build-state.json");
    write_file(logs / "ownership-map.tsv", "");
    require(deploy_error(options).empty(), "an empty ownership map is accepted");
    fs::remove(logs / "ownership-map.tsv");

    // No owners applied, or a rootfs alfs-next did not build: nothing to lose.
    alfs::runner::DeployOptions ownerless = options;
    ownerless.apply_owners = false;
    require(deploy_error(ownerless).empty(), "a deployment without owners reads no logs");
    fs::remove(rootfs / "var" / "lib" / "alfs" / "installed.json");
    require(deploy_error(options).empty(), "a rootfs without alfs-next's database is deployed");

    // A link planted in the rootfs is resolved inside it, never on the host.
    write_file(root / "host-state" / "lib" / "alfs" / "installed.json", "{}");
    fs::remove_all(rootfs / "var");
    fs::create_directory_symlink(root / "host-state", rootfs / "var");
    require(deploy_error(options).empty(),
            "the database check does not follow a link out of the rootfs");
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
/// @throws std::runtime_error If a check fails.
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
    require(mode_of(tool) == 04755, "a set-user-ID file keeps its mode");
    require(read_file(target / "usr" / "share" / long_name) == "long\n",
            "a 250-byte file name is deployed");
    if (tagged)
    {
        std::array<char, 8> value{};
        require(::getxattr(tool.c_str(), "user.alfs.tag", value.data(), value.size()) == 4 &&
                    std::string(value.data(), 4) == "kept",
                "a user extended attribute is copied");

        // An unchanged file is still metadata-synchronized. An attribute that
        // exists only on the target must be removed, not left behind.
        const bool stale = ::setxattr(tool.c_str(), "user.alfs.stale", "stale", 5, 0) == 0;
        if (!stale)
        {
            alfs::test::skip_check("attribute removal check needs user xattrs");
        }
        else
        {
            const auto synchronized = alfs::runner::deploy_rootfs(options);
            require(synchronized.copied_files == 0, "an unchanged file is not copied again");
            errno = 0;
            require(::lgetxattr(tool.c_str(), "user.alfs.stale", nullptr, 0) < 0 &&
                        errno == ENODATA,
                    "a target-only attribute is removed from an unchanged file");
        }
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
        require(redeploy.copied_files == 0,
                "a redeploy that only changes the group copies nothing");
        struct stat info{};
        ::lstat(tool.c_str(), &info);
        require(info.st_gid == ::getgid(), "the redeploy sets the group");
        require(mode_of(tool) == 04755, "the set-user-ID bit survives the group change");
    }
    else
    {
        alfs::test::skip_check("set-user-ID redeploy check needs a supplementary group");
    }

    // An unreadable rootfs directory must fail the deployment, not empty the
    // matching target directory under --delete.
    write_file(rootfs / "opt" / "secret" / "data", "secret\n");
    (void)alfs::runner::deploy_rootfs(options);
    require(fs::exists(target / "opt" / "secret" / "data"),
            "the file of a readable directory is deployed");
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
        require(failed, "an unreadable rootfs directory fails the deployment");
        require(fs::exists(target / "opt" / "secret" / "data"),
                "a failed --delete keeps the target's data");
    }
}

/// @brief Checks that an attribute write failure is reported, not ignored.
/// @param root Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_attribute_sync_failure(const fs::path &root)
{
    const fs::path source = root / "attribute-source";
    const fs::path destination = root / "attribute-destination";
    write_file(source, "source");
    write_file(root / "attribute-target", "target");
    fs::create_symlink(root / "attribute-target", destination);
    const bool tagged = ::setxattr(source.c_str(), "user.alfs.failure", "value", 5, 0) == 0;
    if (!tagged)
    {
        alfs::test::skip_check("attribute failure check needs user xattrs");
        return;
    }

    // Linux does not permit setting user attributes on a symbolic link with
    // lsetxattr(), even for root. This makes the write failure deterministic.
    bool failed = false;
    try
    {
        alfs::runner::copy_extended_attributes(source, destination);
    }
    catch (const std::runtime_error &error)
    {
        failed = std::string(error.what()).find("user.alfs.failure") != std::string::npos;
    }
    require(failed, "an attribute write failure must be reported");
}

/// @brief Deploys read-only and owner-unreadable files with attributes twice as an unprivileged
/// user.
/// @throws std::runtime_error If a check fails.
void check_read_only_attribute_deploy()
{
    require(::geteuid() != 0, "the read-only attribute check runs unprivileged");
    const alfs::test::TempDir scratch("alfs-readonly-xattr");
    const fs::path &root = scratch.path();
    const fs::path rootfs = root / "rootfs";
    const fs::path target = root / "target";
    const fs::path source = rootfs / "etc" / "readonly";
    // A file its owner cannot read either (a rootless build's 0000 file):
    // reading its user attribute needs read permission on the source.
    const fs::path private_source = rootfs / "etc" / "private";
    write_file(source, "read only\n");
    write_file(private_source, "private\n");
    if (::setxattr(source.c_str(), "user.alfs.tag", "one", 3, 0) != 0 ||
        ::setxattr(private_source.c_str(), "user.alfs.tag", "sec", 3, 0) != 0)
    {
        alfs::test::skip_check("read-only attribute check needs user xattrs");
        return;
    }
    require(::chmod(source.c_str(), 0444) == 0 && ::chmod(private_source.c_str(), 0) == 0,
            "the source files get their final modes");
    fs::create_directories(target);

    // copy_staged_rootfs(), used by image staging, deploys with these same
    // rootless options. The copier temporarily opens the final 0444 mode for
    // lsetxattr() and restores it before returning.
    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.apply_owners = false;
    options.force = true;
    options.require_mount = false;
    const auto first = alfs::runner::deploy_rootfs(options);
    require(first.copied_files == 2, "both files are copied");
    const fs::path destination = target / "etc" / "readonly";
    const fs::path private_destination = target / "etc" / "private";
    require(mode_of(destination) == 0444 && mode_of(private_destination) == 0,
            "the final modes are kept after the attributes are copied");
    const auto attribute_of = [](const fs::path &path)
    {
        const fs::perms mode = fs::symlink_status(path).permissions();
        fs::permissions(path, fs::perms::owner_read, fs::perm_options::add);
        std::array<char, 8> value{};
        const ssize_t size = ::lgetxattr(path.c_str(), "user.alfs.tag", value.data(), value.size());
        fs::permissions(path, mode);
        return size < 0 ? std::string() : std::string(value.data(), static_cast<std::size_t>(size));
    };
    require(attribute_of(destination) == "one", "a read-only file gets its user attribute");
    require(attribute_of(private_destination) == "sec",
            "an owner-unreadable file gets its user attribute");
    require(mode_of(private_source) == 0, "the source keeps its mode");

    // Change only metadata, leaving size and mtime unchanged. Also leave a
    // stale attribute on the already-read-only destination: the second run
    // must temporarily open it for both setting and removing attributes.
    require(::chmod(source.c_str(), 0644) == 0 &&
                ::setxattr(source.c_str(), "user.alfs.tag", "two", 3, 0) == 0 &&
                ::chmod(source.c_str(), 0444) == 0,
            "the source attribute changes");
    require(::chmod(destination.c_str(), 0644) == 0 &&
                ::setxattr(destination.c_str(), "user.alfs.stale", "old", 3, 0) == 0 &&
                ::chmod(destination.c_str(), 0444) == 0,
            "the destination gets a stale attribute");
    const auto second = alfs::runner::deploy_rootfs(options);
    require(second.copied_files == 0 && second.unchanged_files == 2,
            "a metadata-only change copies nothing");
    require(mode_of(destination) == 0444, "the read-only mode is restored");
    require(attribute_of(destination) == "two", "a changed attribute is updated in place");
    errno = 0;
    require(::lgetxattr(destination.c_str(), "user.alfs.stale", nullptr, 0) < 0 && errno == ENODATA,
            "a stale attribute is removed from a read-only file");
}

/// @brief Runs the read-only attribute deployment check without root privileges.
/// @throws std::runtime_error If a check fails.
void test_read_only_attribute_deploy()
{
    if (::geteuid() != 0)
    {
        check_read_only_attribute_deploy();
        return;
    }

    // Root bypasses the permission check that this regression exercises.
    // Drop to an unprivileged account in a child, which can create its own
    // scratch directory below /tmp after the drop.
    std::cout.flush();
    const pid_t child = ::fork();
    require(child >= 0, "fork() works");
    if (child == 0)
    {
        if (::setenv("TMPDIR", "/tmp", 1) != 0 || ::setgroups(0, nullptr) != 0 ||
            ::setgid(65534) != 0 || ::setuid(65534) != 0)
            ::_exit(77);
        try
        {
            check_read_only_attribute_deploy();
        }
        catch (const std::exception &error)
        {
            std::cerr << "read-only attribute deployment: " << error.what() << '\n';
            ::_exit(1);
        }
        std::cout.flush();
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0)
        require(errno == EINTR, "waitpid() fails only when interrupted");
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
    {
        alfs::test::skip_check("read-only attribute check needs an unprivileged UID");
        return;
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "the unprivileged read-only attribute deployment succeeds");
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
/// @throws std::runtime_error If a check fails.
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
    require(fs::is_symlink(target / "data") && fs::is_regular_file(target / "plain"),
            "a dry run leaves the link and the file in place");
    options.dry_run = false;
    const auto result = alfs::runner::deploy_rootfs(options);
    require(fs::is_directory(target / "data") && !fs::is_symlink(target / "data") &&
                fs::exists(elsewhere / "sub" / "extra"),
            "the directory replaces the link without writing through it");
    require(
        result.copied_files == 4 && result.removed == 2 && result.created_directories == 3,
        "the replacement copies four files, removes two entries, and creates three directories");
    require(preview.copied_files == result.copied_files &&
                preview.unchanged_files == result.unchanged_files &&
                preview.removed == result.removed &&
                preview.created_directories == result.created_directories,
            "the dry run counts what the real run does");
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
/// @throws std::runtime_error If a check fails.
void mount_tmpfs(const fs::path &path)
{
    fs::create_directories(path);
    const int status = ::mount("tmpfs", path.c_str(), "tmpfs", 0, "mode=0755");
    require(status == 0, "the tmpfs is mounted");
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
/// @throws std::runtime_error If a check fails.
void check_mount_boundaries(const fs::path &root)
{
    const fs::path rootfs = root / "mount-rootfs";
    const fs::path target = root / "mount-target";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0::/root:/bin/bash\n");
    write_file(rootfs / "boot" / "vmlinuz", "kernel");
    // The rootfs has its own loader for the ESP the target mounts at boot/efi.
    write_file(rootfs / "boot" / "efi" / "grubx64.efi", "deployed loader\n");
    fs::create_directories(rootfs / "home");
    // The same bytes as the file another file system is bind-mounted over at
    // opt/store, but another mode: a redeploy changes only its metadata.
    write_file(rootfs / "opt" / "store", "stored\n");
    fs::permissions(rootfs / "opt" / "store", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
    fs::create_directories(target);

    alfs::runner::DeployOptions options;
    options.rootfs = rootfs;
    options.target = target;
    options.apply_owners = false;
    options.remove_extra = true;
    // An unmounted target is refused; a mounted partition is accepted.
    require(refused(options), "an unmounted target is refused");
    mount_tmpfs(target);
    require(alfs::runner::is_mount_point(target) && !refused(options),
            "a tmpfs-mounted target is accepted");
    const auto first = alfs::runner::deploy_rootfs(options);
    // Only the target's own file system was written, so only it is flushed.
    require(first.flushed_filesystems == std::vector<std::string>{"/"},
            "the first deployment flushes only the target's own file system");

    // An ESP the rootfs does not know, a separate /home (a bind mount of the
    // same file system, which only statx tells apart), a disk mounted below an
    // extra directory, and an extra directory with no mount at all.
    mount_tmpfs(target / "boot" / "efi");
    write_file(target / "boot" / "efi" / "EFI" / "BOOT" / "BOOTX64.EFI", "loader");
    write_file(target / "home" / "alice" / "notes", "user data");
    const int bound =
        ::mount((target / "home").c_str(), (target / "home").c_str(), nullptr, MS_BIND, nullptr);
    require(bound == 0, "the home directory is bound onto itself");
    mount_tmpfs(target / "mnt" / "extra" / "disk");
    write_file(target / "mnt" / "extra" / "disk" / "file", "other disk");
    write_file(target / "old-stuff" / "file", "stale");
    // A regular file bind-mounted from a second file system: the deployment
    // sees the same size and time and changes only its mode, which lands on
    // that file system, not on the one holding the name.
    const fs::path other = root / "bind-source";
    mount_tmpfs(other);
    write_file(other / "store", "stored\n");
    fs::last_write_time(other / "store", fs::last_write_time(rootfs / "opt" / "store"));
    const int bound_file = ::mount((other / "store").c_str(), (target / "opt" / "store").c_str(),
                                   nullptr, MS_BIND, nullptr);
    require(bound_file == 0, "the file of the second file system is bound at opt/store");
    const auto kept = [](const alfs::runner::DeployResult &result)
    {
        std::vector<std::string> mounts = result.kept_mounts;
        std::ranges::sort(mounts);
        return mounts == std::vector<std::string>{"/boot/efi", "/home", "/mnt/extra/disk"};
    };

    options.dry_run = true;
    const auto preview = alfs::runner::deploy_rootfs(options);
    require(preview.removed == 1 && kept(preview) && fs::exists(target / "old-stuff"),
            "a dry run with --delete counts the extra directory, keeps the mounts, and removes "
            "nothing");
    require(preview.flushed_filesystems.empty(), "a dry run flushes no file system");
    options.dry_run = false;
    const auto result = alfs::runner::deploy_rootfs(options);
    require(result.removed == 1 && kept(result) && !fs::exists(target / "old-stuff"),
            "--delete removes the plain extra directory but no mount");
    require(read_file(target / "boot" / "efi" / "EFI" / "BOOT" / "BOOTX64.EFI") == "loader",
            "the ESP mounted at boot/efi is left alone");
    require(read_file(target / "boot" / "efi" / "grubx64.efi") == "deployed loader\n",
            "the loader of the rootfs is deployed into the mounted ESP");
    require(read_file(target / "home" / "alice" / "notes") == "user data",
            "the bind-mounted home is left alone");
    require(read_file(target / "mnt" / "extra" / "disk" / "file") == "other disk",
            "the tmpfs below an extra directory is left alone");
    require(read_file(target / "boot" / "vmlinuz") == "kernel",
            "the kernel is deployed next to the mounted ESP");
    // The mounts really are separate file systems, so one syncfs cannot cover them.
    require(device_of(target) != device_of(target / "boot" / "efi") &&
                device_of(target) != device_of(target / "mnt" / "extra" / "disk") &&
                device_of(target / "boot" / "efi") != device_of(target / "mnt" / "extra" / "disk"),
            "the target, the ESP, and the disk are separate file systems");
    // The bind-mounted file lies on another file system than its name, and
    // the deployment changed only its mode there.
    require(device_of(target / "opt" / "store") != device_of(target / "opt"),
            "the bound file lies on another file system than its name");
    require(mode_of(target / "opt" / "store") == 0600,
            "the metadata-only update corrects the bound file's mode");
    // Every file system the deployment wrote is flushed before it reports
    // success: the target's own, the ESP it wrote the loader into, and the
    // file system of the bind-mounted file whose mode it corrected — but
    // not the disk mount it only left alone.
    require(result.flushed_filesystems == std::vector<std::string>{"/", "/boot/efi", "/opt/store"},
            "every written file system is flushed, named by its mount");

    // A mounted directory the rootfs now has as a file stops the deployment
    // instead of being emptied.
    mount_tmpfs(target / "srv");
    write_file(target / "srv" / "data", "served");
    write_file(rootfs / "srv", "now a file");
    options.dry_run = true;
    require(deploy_fails(options),
            "a mounted directory the rootfs now has as a file fails the dry run");
    options.dry_run = false;
    require(deploy_fails(options),
            "a mounted directory the rootfs now has as a file fails the deployment");
    require(read_file(target / "srv" / "data") == "served", "the mounted directory's data is kept");
}

/// @brief Checks that a deployment never removes anything on another mounted file system.
///
/// @details Runs in a child process with its own user and mount namespace;
/// skipped where unprivileged user namespaces are not allowed.
///
/// @param root Scratch directory.
/// @throws std::runtime_error If a check fails.
void test_mount_boundaries(const fs::path &root)
{
    std::cout.flush();
    const pid_t child = ::fork();
    require(child >= 0, "the child process starts");
    if (child == 0)
    {
        if (!enter_mount_namespace())
            ::_exit(77);
        // A failed check ends the child here, never in the caller's code.
        try
        {
            check_mount_boundaries(root);
        }
        catch (const std::exception &error)
        {
            std::cerr << error.what() << '\n';
            ::_exit(1);
        }
        std::cout.flush();
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0)
        require(errno == EINTR, "waiting for the child is only interrupted by signals");
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
    {
        alfs::test::skip_check("mount boundary checks need an unprivileged mount namespace");
        return;
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "the mount boundary checks pass in the child");
}
} // namespace

/// @brief Verifies deploying a staged rootfs onto a mounted target.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path root = alfs::test::make_temp_dir("alfs-test-deploy");
    make_rootfs(root / "rootfs");
    cases.run("excludes", test_excludes);
    cases.run("target_checks", [&] { test_target_checks(root); });
    cases.run("deploy", [&] { test_deploy(root); });
    cases.run("deploy_metadata", [&] { test_deploy_metadata(root); });
    cases.run("missing_ownership_logs", [&] { test_missing_ownership_logs(root); });
    cases.run("attribute_sync_failure", [&] { test_attribute_sync_failure(root); });
    cases.run("read_only_attribute_deploy", test_read_only_attribute_deploy);
    cases.run("dry_run_replacements", [&] { test_dry_run_replacements(root); });
    cases.run("temporary_collisions", [&] { test_temporary_collisions(root); });
    cases.run("concurrent_deploy", [&] { test_concurrent_deploy(root); });
    cases.run("mount_boundaries", [&] { test_mount_boundaries(root); });
    fs::remove_all(root);
    return cases.finish();
}
