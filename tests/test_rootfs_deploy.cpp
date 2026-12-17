#include "alfs/runner/RootfsDeploy.hpp"
#include "TestTempDir.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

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
    options.default_uid = ::getuid();
    options.default_gid = ::getgid();
    options.force = true;
    (void)alfs::runner::deploy_rootfs(options);
    const fs::path tool = target / "usr" / "bin" / "su-tool";
    assert(mode_of(tool) == 04755);
    assert(read_file(target / "usr" / "share" / long_name) == "long\n");
    if (tagged)
    {
        char value[8] = {};
        assert(::getxattr(tool.c_str(), "user.alfs.tag", value, sizeof(value)) == 4 &&
               std::string(value, 4) == "kept");
    }

    // chown clears set-user-ID; a redeploy that fixes the owner of an unchanged
    // file must restore the bit even though the modes looked equal before.
    std::vector<gid_t> groups(static_cast<std::size_t>(std::max(::getgroups(0, nullptr), 0)));
    groups.resize(static_cast<std::size_t>(
        std::max(::getgroups(static_cast<int>(groups.size()), groups.data()), 0)));
    const auto other = std::find_if(groups.begin(), groups.end(),
                                    [](gid_t group) { return group != ::getgid(); });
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
        std::cout << "[SKIP] set-user-ID redeploy check needs a supplementary group\n";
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
} // namespace

/// @brief Verifies deploying a staged rootfs onto a mounted target.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    const fs::path root =
        alfs::test::make_temp_dir("alfs-test-deploy");
    make_rootfs(root / "rootfs");
    test_excludes();
    test_target_checks(root);
    test_deploy(root);
    test_deploy_metadata(root);
    fs::remove_all(root);
    std::cout << "All rootfs deploy tests passed!\n";
    return 0;
}
