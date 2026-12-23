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
#include <string_view>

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

/// @brief Checks that a tree cleanup stays inside the root and never follows a link out of it.
///
/// @details It removes the .la files below usr/lib (with an ImageMagick filter),
/// and it must not walk a directory link a build command planted (usr/local ->
/// <absolute host path>, or a relative link climbing out), while a link that
/// stays inside the root is resolved as the chroot resolves it.
/// @throws std::runtime_error If a host file is removed, followed, or a kept one goes.
void test_tree_removal_stays_inside_the_root()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const fs::path outside = scratch / "outside";
    fs::create_directories(rootfs / "usr" / "lib" / "ImageMagick-7");
    fs::create_directories(outside / "lib");
    write_text(outside / "lib" / "host.la", "host\n");
    write_text(rootfs / "usr" / "lib" / "libfoo.la", "obsolete\n");
    write_text(rootfs / "usr" / "lib" / "libbar.so", "shared\n");
    write_text(rootfs / "usr" / "lib" / "ImageMagick-7" / "png.la", "module metadata\n");

    const auto keep_imagemagick = [](std::string_view path)
    {
        return path.find("ImageMagick") != std::string_view::npos;
    };
    require(alfs::core::remove_regular_files_in_tree(rootfs, "usr/lib", ".la", keep_imagemagick) ==
                1,
            "only the plain .la file should be removed");
    require(!fs::exists(rootfs / "usr" / "lib" / "libfoo.la"), "the .la file should be gone");
    require(fs::is_regular_file(rootfs / "usr" / "lib" / "ImageMagick-7" / "png.la"),
            "a file the filter keeps must stay");
    require(fs::is_regular_file(rootfs / "usr" / "lib" / "libbar.so"),
            "files without the extension must stay");
    require(alfs::core::remove_regular_files_in_tree(rootfs, "usr/nonexistent", ".la") == 0,
            "a missing directory removes nothing");

    // A build command plants usr/local -> <absolute host path>.
    fs::create_symlink(outside, rootfs / "usr" / "local");
    require(alfs::core::remove_regular_files_in_tree(rootfs, "usr/local/lib", ".la") == 0,
            "a directory link leading outside the root removes nothing");
    require(fs::is_regular_file(outside / "lib" / "host.la"),
            "a host file must never be removed through a directory link");

    // The same with a relative link that climbs out of the root.
    fs::remove(rootfs / "usr" / "local");
    fs::create_symlink("../../../" + outside.relative_path().string(), rootfs / "usr" / "local");
    require(alfs::core::remove_regular_files_in_tree(rootfs, "usr/local/lib", ".la") == 0,
            "a climbing link removes nothing");
    require(fs::is_regular_file(outside / "lib" / "host.la"), "a host file must never be removed");

    // A link that stays inside the root is followed, as the chroot would do.
    fs::remove(rootfs / "usr" / "local");
    fs::create_directories(rootfs / "usr" / "local");
    fs::create_symlink("/usr/lib", rootfs / "usr" / "local" / "lib");
    write_text(rootfs / "usr" / "lib" / "liblocal.la", "obsolete\n");
    require(alfs::core::remove_regular_files_in_tree(rootfs, "usr/local/lib", ".la",
                                                     keep_imagemagick) == 1 &&
                !fs::exists(rootfs / "usr" / "lib" / "liblocal.la"),
            "a link inside the root is resolved inside it");
    require(fs::is_regular_file(outside / "lib" / "host.la"), "a host file must never be removed");
}

/// @brief Checks that a file copy is confined to the root, intermediate links included.
/// @throws std::runtime_error If a host file is written or replaced.
void test_copy_stays_inside_the_root()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const fs::path outside = scratch / "outside";
    const fs::path source = scratch / "custom-fstab";
    write_text(source, "UUID=1234 / ext4 defaults 1 1\n");
    fs::create_directories(outside);
    fs::create_directories(rootfs);
    write_text(outside / "fstab", "host\n");
    // A build command plants etc -> <absolute host path>. While nothing is at
    // the link's target inside the root, the copy is refused rather than
    // written onto the host.
    fs::create_symlink(outside, rootfs / "etc");
    bool refused_link = false;
    try
    {
        alfs::core::copy_file_atomically(source, rootfs / "etc" / "fstab", rootfs);
    }
    catch (const std::runtime_error &)
    {
        refused_link = true;
    }
    require(refused_link, "a directory link leading nowhere inside the root is refused");
    require(read_text(outside / "fstab") == "host\n", "a host file must never be replaced");

    // Once the link's target exists inside the root, the copy lands there.
    fs::create_directories(rootfs / outside.relative_path());
    alfs::core::copy_file_atomically(source, rootfs / "etc" / "fstab", rootfs, 0644);

    require(read_text(outside / "fstab") == "host\n", "a host file must never be replaced");
    require(entry_count(outside) == 1, "nothing may be written outside the target");
    // Inside the target the absolute link means <rootfs><outside>.
    const fs::path installed = rootfs / outside.relative_path() / "fstab";
    require(read_text(installed) == "UUID=1234 / ext4 defaults 1 1\n",
            "the copy must land inside the target");
    require((fs::status(installed).permissions() & fs::perms::all) ==
                (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                 fs::perms::others_read),
            "the copy gets the requested 0644");

    // An existing link at the file itself is replaced, not written through.
    const fs::path victim = scratch / "victim";
    write_text(victim, "precious\n");
    fs::remove_all(rootfs);
    fs::create_directories(rootfs / "etc");
    fs::create_symlink(victim, rootfs / "etc" / "fstab");
    alfs::core::copy_file_atomically(source, rootfs / "etc" / "fstab", rootfs);

    require(read_text(victim) == "precious\n", "the link target must stay untouched");
    require(fs::is_regular_file(fs::symlink_status(rootfs / "etc" / "fstab")),
            "the link itself must be replaced by the copy");
    require(read_text(rootfs / "etc" / "fstab") == "UUID=1234 / ext4 defaults 1 1\n",
            "the copy must replace the link's name");

    bool refused = false;
    try
    {
        alfs::core::copy_file_atomically(scratch / "missing-fstab", rootfs / "etc" / "fstab",
                                         rootfs);
    }
    catch (const std::runtime_error &)
    {
        refused = true;
    }
    require(refused, "a missing source file must be refused");
    require(read_text(rootfs / "etc" / "fstab") == "UUID=1234 / ext4 defaults 1 1\n",
            "a refused copy must leave the file unchanged");
}

/// @brief Runs a call and returns the message of the std::runtime_error it throws.
/// @param call Call to run.
/// @return The message, or an empty string when the call returns.
/// @throws None beyond what @p call throws other than std::runtime_error.
template <typename Call>
std::string error_of(const Call &call)
{
    try
    {
        call();
    }
    catch (const std::runtime_error &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Tells whether a descriptor names a directory.
/// @param descriptor Open descriptor, or -1.
/// @param path Directory it should name.
/// @return True when both are the same directory (device and inode).
/// @throws None.
bool same_directory(int descriptor, const fs::path &path)
{
    struct stat opened{};
    struct stat expected{};
    return descriptor >= 0 && ::fstat(descriptor, &opened) == 0 &&
           ::stat(path.c_str(), &expected) == 0 && S_ISDIR(opened.st_mode) &&
           opened.st_dev == expected.st_dev && opened.st_ino == expected.st_ino;
}

/// @brief Tells whether a descriptor is an `O_PATH` one.
/// @param descriptor Open descriptor.
/// @return True for `O_PATH`.
/// @throws None.
bool is_path_descriptor(int descriptor)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
    const int flags = ::fcntl(descriptor, F_GETFL);
    return flags >= 0 && (flags & O_PATH) != 0;
}

/// @brief Creates missing directories, the root included, and opens the last one of the
///        requested kind, from a path or from an open directory.
/// @throws std::runtime_error If a check fails.
void test_no_follow_walk_creates_and_opens()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const alfs::core::FileDescriptor created = alfs::core::open_directory_no_follow(
        rootfs, "var/lib/alfs", {.create = true, .path_only = false});
    require(same_directory(created.get(), rootfs / "var/lib/alfs"),
            "the missing root and every directory below it are created and the last one opened");
    require(!is_path_descriptor(created.get()), "without path_only the descriptor reads");

    const alfs::core::FileDescriptor path_only = alfs::core::open_directory_no_follow(
        rootfs, "/var/lib/alfs/overlay", {.create = true, .path_only = true});
    require(same_directory(path_only.get(), rootfs / "var/lib/alfs/overlay") &&
                is_path_descriptor(path_only.get()),
            "path_only opens an O_PATH descriptor, and a leading / is ignored");

    const alfs::core::FileDescriptor root =
        alfs::core::open_directory_no_follow(rootfs, "", {.create = false, .path_only = true});
    require(same_directory(root.get(), rootfs), "an empty path opens the root itself");

    const alfs::core::FileDescriptor below = alfs::core::open_directory_no_follow(
        root.get(), rootfs, "var/./lib", {.create = false, .path_only = false});
    require(same_directory(below.get(), rootfs / "var/lib") && !is_path_descriptor(below.get()),
            "a walk from an open O_PATH directory opens the kind it asks for");
    const alfs::core::FileDescriptor again = alfs::core::open_directory_no_follow(
        below.get(), rootfs / "var/lib", ".", {.create = false, .path_only = true});
    require(same_directory(again.get(), rootfs / "var/lib") && is_path_descriptor(again.get()),
            "a walk without a name opens its start directory again");

    fs::create_directory_symlink(rootfs, scratch / "rootfs-link");
    const alfs::core::FileDescriptor through_link = alfs::core::open_directory_no_follow(
        scratch / "rootfs-link", "var", {.create = false, .path_only = false});
    require(same_directory(through_link.get(), rootfs / "var"),
            "a link leading to the root is followed: the root is the caller's own path");
}

/// @brief Without creating, a missing root or directory gives an empty result and nothing is
///        made.
/// @throws std::runtime_error If a check fails.
void test_no_follow_walk_without_create()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    require(
        !alfs::core::open_directory_no_follow(rootfs, "var", {.create = false, .path_only = false}),
        "a missing root gives an empty result");
    require(!fs::exists(rootfs), "a missing root is not created");

    fs::create_directories(rootfs / "var");
    for (const bool path_only : {false, true})
    {
        require(!alfs::core::open_directory_no_follow(rootfs, "var/lib/alfs",
                                                      {.create = false, .path_only = path_only}),
                "a missing directory gives an empty result");
        const alfs::core::FileDescriptor var = alfs::core::open_directory_no_follow(
            rootfs, "var", {.create = false, .path_only = path_only});
        require(!alfs::core::open_directory_no_follow(var.get(), rootfs / "var", "lib",
                                                      {.create = false, .path_only = path_only}),
                "a missing directory below an open one gives an empty result");
    }
    require(fs::is_empty(rootfs / "var"), "nothing is created without create");
}

/// @brief Refuses a symbolic link in place of any directory on the way, naming it, and creates
///        or opens nothing behind it; refuses a file there as not a directory.
/// @throws std::runtime_error If a check fails.
void test_no_follow_walk_refuses_links()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    const fs::path rootfs = scratch / "rootfs";
    const fs::path outside = scratch / "outside";
    for (const std::string place : {"var", "var/lib", "var/lib/alfs"})
    {
        for (const bool create : {false, true})
        {
            for (const bool path_only : {false, true})
            {
                fs::remove_all(rootfs);
                fs::remove_all(outside);
                fs::create_directories(outside / "lib" / "alfs");
                fs::create_directories((rootfs / place).parent_path());
                fs::create_directory_symlink(outside, rootfs / place);
                const std::string error = error_of(
                    [&]
                    {
                        static_cast<void>(alfs::core::open_directory_no_follow(
                            rootfs, "var/lib/alfs/overlay",
                            {.create = create, .path_only = path_only}));
                    });
                std::string message = "a link at " + place + " is refused, naming it: ";
                message += error;
                require(error.starts_with((rootfs / place).string() +
                                          " is a symbolic link, which a build step may have put "
                                          "in its place; alfs-next does not follow it out of the "
                                          "root filesystem. Make it a directory again."),
                        message);
                require(fs::is_empty(outside / "lib" / "alfs"),
                        "nothing is created behind the link at " + place);
            }
        }
    }

    fs::remove_all(rootfs);
    fs::create_directories(rootfs / "var");
    fs::create_symlink(scratch / "missing", rootfs / "var" / "lib");
    require(error_of(
                [&]
                {
                    static_cast<void>(alfs::core::open_directory_no_follow(
                        rootfs, "var/lib", {.create = true, .path_only = true}));
                })
                .starts_with((rootfs / "var" / "lib").string() + " is a symbolic link"),
            "a dangling link is refused, not created through");
    require(!fs::exists(scratch / "missing"), "nothing is created at a dangling link's target");

    fs::remove(rootfs / "var" / "lib");
    write_text(rootfs / "var" / "lib", "not a directory\n");
    const alfs::core::FileDescriptor var =
        alfs::core::open_directory_no_follow(rootfs, "var", {.create = false, .path_only = false});
    require(error_of(
                [&]
                {
                    static_cast<void>(
                        alfs::core::open_directory_no_follow(var.get(), rootfs / "var", "lib/alfs",
                                                             {.create = true, .path_only = false}));
                }) == (rootfs / "var" / "lib").string() + " is not a directory.",
            "a file in place of a directory is refused as not a directory");
    require(!error_of(
                 [&]
                 {
                     static_cast<void>(alfs::core::open_directory_no_follow(
                         rootfs, "var/../..", {.create = false, .path_only = true}));
                 })
                 .empty(),
            "a path that leaves the root is refused");
}

/// @brief Names a symbolic link as one in the message for an entry of the wrong type.
/// @throws std::runtime_error If a check fails.
void test_wrong_type_message()
{
    const alfs::test::TempDir scratch("alfs-safe-file");
    fs::create_symlink(scratch / "elsewhere", scratch / "map");
    fs::create_directory(scratch / "directory");
    const alfs::core::FileDescriptor directory(
        ::open(scratch.path().c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    require(alfs::core::wrong_type_message(directory.get(), "map", "/r/map", "a regular file") ==
                "/r/map is a symbolic link, which a build step may have put in its place; "
                "alfs-next does not follow it out of the root filesystem. Make it a regular file "
                "again.",
            "a link is named as one, with how to repair it");
    require(alfs::core::wrong_type_message(directory.get(), "directory", "/r/directory",
                                           "a regular file") ==
                "/r/directory is not a regular file.",
            "another type is named as not the expected one");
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

/// @brief Runs the safe file tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("replaces_link_instead_of_following_it", test_replaces_link_instead_of_following_it);
    cases.run("keeps_mode_of_replaced_file", test_keeps_mode_of_replaced_file);
    cases.run("requested_mode", test_requested_mode);
    cases.run("absolute_link_in_target_stays_inside", test_absolute_link_in_target_stays_inside);
    cases.run("relative_link_cannot_climb_out", test_relative_link_cannot_climb_out);
    cases.run("exclusive_create", test_exclusive_create);
    cases.run("read_regular_file", test_read_regular_file);
    cases.run("paths_outside_root_are_refused", test_paths_outside_root_are_refused);
    cases.run("uninstall_does_not_follow_planted_directory_link",
              test_uninstall_does_not_follow_planted_directory_link);
    cases.run("tree_removal_stays_inside_the_root", test_tree_removal_stays_inside_the_root);
    cases.run("copy_stays_inside_the_root", test_copy_stays_inside_the_root);
    cases.run("no_follow_walk_creates_and_opens", test_no_follow_walk_creates_and_opens);
    cases.run("no_follow_walk_without_create", test_no_follow_walk_without_create);
    cases.run("no_follow_walk_refuses_links", test_no_follow_walk_refuses_links);
    cases.run("wrong_type_message", test_wrong_type_message);
    cases.run("child_descriptors_are_closed", test_child_descriptors_are_closed);
    return cases.finish();
}
