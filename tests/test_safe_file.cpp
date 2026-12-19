/// @file test_safe_file.cpp
/// @brief Durable, symlink-safe writes into a target and descriptor hygiene of forked children.

#include "alfs/core/ChildDescriptors.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::test::require;

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Its contents.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Writes a whole file.
/// @param path File to write.
/// @param text Contents.
/// @throws None.
void write_text(const fs::path &path, const std::string &text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
}

/// @brief Counts entries of a directory.
/// @param directory Directory to list.
/// @return Number of entries.
/// @throws std::filesystem::filesystem_error If it cannot be listed.
std::size_t entry_count(const fs::path &directory)
{
    return static_cast<std::size_t>(
        std::distance(fs::directory_iterator(directory), fs::directory_iterator{}));
}

void test_replaces_link_instead_of_following_it()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path victim = scratch / "victim";
    write_text(victim, "precious\n");
    fs::create_directory(scratch / "state");
    fs::create_symlink(victim, scratch / "state" / "build-state.json");

    alfs::core::write_file_atomically(scratch / "state" / "build-state.json", "{}\n");

    require(read_text(victim) == "precious\n", "the link target must stay untouched");
    require(fs::is_regular_file(fs::symlink_status(scratch / "state" / "build-state.json")),
            "the link itself must be replaced by the new file");
    require(read_text(scratch / "state" / "build-state.json") == "{}\n", "new contents expected");
    require(entry_count(scratch / "state") == 1, "no temporary file may stay behind");
}

void test_keeps_mode_of_replaced_file()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path file = scratch / "config";
    write_text(file, "old\n");
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);

    alfs::core::write_file_atomically(file, "new\n");

    require(read_text(file) == "new\n", "contents must be replaced");
    require((fs::status(file).permissions() & fs::perms::all) ==
                (fs::perms::owner_read | fs::perms::owner_write),
            "the old permission bits must be kept");
}

/// @brief Checks a requested mode: it replaces the old file's mode and does not depend on
/// the umask.
/// @throws std::runtime_error If a file gets other permission bits.
void test_requested_mode()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::perms owner_only = fs::perms::owner_read | fs::perms::owner_write;
    const auto permissions = [](const fs::path &path)
    {
        return fs::status(path).permissions() & fs::perms::all;
    };
    const fs::path file = scratch / "distro.toml";
    write_text(file, "old\n");
    fs::permissions(file, owner_only | fs::perms::group_read | fs::perms::others_read);

    alfs::core::write_file_atomically(file, "secret\n", {}, 0600);
    require(read_text(file) == "secret\n", "contents must be replaced");
    require(permissions(file) == owner_only, "a requested mode replaces the old file's mode");

    const mode_t old_umask = ::umask(0);
    alfs::core::write_file_atomically(scratch / "open-umask", "secret\n", {}, 0600);
    alfs::core::write_file_atomically(scratch / "plain", "plain\n");
    (void)::umask(0277);
    alfs::core::write_file_atomically(scratch / "tight-umask", "secret\n", {}, 0600);
    (void)::umask(old_umask);
    require(permissions(scratch / "open-umask") == owner_only &&
                permissions(scratch / "tight-umask") == owner_only,
            "a new file gets the requested mode, whatever the umask");
    require(permissions(scratch / "plain") ==
                (owner_only | fs::perms::group_read | fs::perms::group_write |
                 fs::perms::others_read | fs::perms::others_write),
            "without a mode a new file gets 0666 less the umask");
    require(entry_count(scratch.path()) == 4, "no temporary file may stay behind");
}

void test_absolute_link_in_target_stays_inside()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const fs::path outside = scratch / "outside";
    fs::create_directories(rootfs / "var");
    fs::create_directories(outside);
    // A build command plants var/lib -> <absolute host path>.
    fs::create_symlink(outside, rootfs / "var" / "lib");

    const alfs::runner::InstalledDatabase database;
    bool refused = false;
    try
    {
        alfs::runner::save_installed_database(rootfs, database);
    }
    catch (const std::runtime_error &)
    {
        // Inside the target the link leads nowhere yet: refusing is right.
        refused = true;
    }
    require(refused, "a link leading nowhere inside the target must be refused");
    require(entry_count(outside) == 0, "nothing may be written outside the target");

    // Once the link's target exists inside the target, the write lands there.
    fs::create_directories(rootfs / outside.relative_path());
    alfs::runner::save_installed_database(rootfs, database);
    require(entry_count(outside) == 0, "nothing may be written outside the target");
    // Inside the target the absolute link means <rootfs><outside>.
    require(fs::exists(rootfs / outside.relative_path() / "alfs" / "installed.json"),
            "the link must be resolved inside the target");
}

void test_relative_link_cannot_climb_out()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    fs::create_directories(rootfs / "var" / "lib" / "alfs");
    const fs::path victim = scratch / "victim";
    write_text(victim, "precious\n");
    fs::create_symlink("../../../../../../../../" + victim.relative_path().string(),
                       rootfs / "var" / "lib" / "alfs" / "manifests");

    alfs::runner::PackageManifest manifest;
    manifest.node_id = "lfs/bash";
    try
    {
        alfs::runner::save_package_manifest(manifest, rootfs / "var/lib/alfs/manifests/bash.json",
                                            rootfs);
    }
    catch (const std::runtime_error &error)
    {
        // Refusing is fine: the link leads to nothing inside the target.
        std::cout << "refused as expected: " << error.what() << '\n';
    }
    require(read_text(victim) == "precious\n", "a host file must never be written");
}

void test_exclusive_create()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    fs::create_directories(rootfs / "etc");
    const fs::path victim = scratch / "victim";
    fs::create_symlink(victim, rootfs / "etc" / "hostname");

    require(!alfs::core::create_file_exclusively(rootfs / "etc" / "hostname", "lfs\n", rootfs),
            "a dangling link counts as an existing entry");
    require(!fs::exists(victim), "the link target must not be created");
    require(alfs::core::create_file_exclusively(rootfs / "etc" / "sysconfig" / "console", "x\n",
                                                rootfs),
            "a missing file is created, with its directories");
    require(!alfs::core::create_file_exclusively(rootfs / "etc" / "sysconfig" / "console", "y\n",
                                                 rootfs),
            "an existing file is kept");
    require(read_text(rootfs / "etc" / "sysconfig" / "console") == "x\n", "contents kept");
}

void test_read_regular_file()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    fs::create_directories(rootfs / "etc");
    write_text(scratch / "secret", "host secret\n");
    fs::create_symlink(scratch / "secret", rootfs / "etc" / "resolv.conf");
    write_text(rootfs / "etc" / "hosts", "127.0.0.1 localhost\n");

    require(!alfs::core::read_regular_file(rootfs / "etc" / "resolv.conf", rootfs),
            "a link is no regular file");
    require(!alfs::core::read_regular_file(rootfs / "etc" / "missing", rootfs),
            "a missing file has no contents");
    require(alfs::core::read_regular_file(rootfs / "etc" / "hosts", rootfs) ==
                std::string("127.0.0.1 localhost\n"),
            "a regular file is read");
}

void test_paths_outside_root_are_refused()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    bool refused = false;
    try
    {
        alfs::core::write_file_atomically(scratch / "elsewhere", "x", scratch / "rootfs");
    }
    catch (const std::runtime_error &)
    {
        refused = true;
    }
    require(refused, "a path that is not below the root must be refused");
}

void test_uninstall_does_not_follow_planted_directory_link()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const fs::path outside = scratch / "outside";
    fs::create_directories(rootfs / "usr" / "share");
    fs::create_directories(outside);
    write_text(outside / "important", "keep me\n");
    fs::create_symlink(outside, rootfs / "usr" / "share" / "evil");

    alfs::runner::PackageManifest manifest;
    manifest.node_id = "evil";
    alfs::runner::TrackedFile file;
    file.path = "/usr/share/evil/important";
    file.type = "file";
    manifest.files.push_back(file);
    (void)alfs::runner::uninstall_package_manifest(manifest, rootfs);

    require(fs::exists(outside / "important"), "a host file must never be removed");
}

void test_child_descriptors_are_closed()
{
    const int leaked = ::open("/dev/null", O_RDONLY); // no O_CLOEXEC on purpose
    require(leaked > 2, "test descriptor expected");
    const pid_t child = ::fork();
    if (child == 0)
    {
        alfs::core::close_descriptors_from(3);
        ::_exit(::fcntl(leaked, F_GETFD) == -1 ? 0
                                               : 1); // NOLINT(cppcoreguidelines-pro-type-vararg)
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "descriptor must be closed");

    const pid_t exec_child = ::fork();
    if (exec_child == 0)
    {
        alfs::core::close_descriptors_on_exec_from(3);
        const std::string check = "test ! -e /proc/self/fd/" + std::to_string(leaked);
        ::execl("/bin/sh", "sh", "-c", check.c_str(), static_cast<char *>(nullptr));
        ::_exit(2);
    }
    ::waitpid(exec_child, &status, 0);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "descriptor must not survive exec");
    ::close(leaked);
}
} // namespace

int main()
{
    try
    {
        test_replaces_link_instead_of_following_it();
        test_keeps_mode_of_replaced_file();
        test_requested_mode();
        test_absolute_link_in_target_stays_inside();
        test_relative_link_cannot_climb_out();
        test_exclusive_create();
        test_read_regular_file();
        test_paths_outside_root_are_refused();
        test_uninstall_does_not_follow_planted_directory_link();
        test_child_descriptors_are_closed();
    }
    catch (const std::exception &error)
    {
        std::cerr << "test_safe_file: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "test_safe_file: all tests passed\n";
    return EXIT_SUCCESS;
}
