#include "alfs/runner/ArchiveIO.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
/// @brief Throws when @p condition is false (works with NDEBUG builds).
/// @param condition Checked condition.
/// @param message Failure description.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

/// @brief Writes a text file, creating parent directories.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("cannot write " + path.string());
    output << text;
}

/// @brief Reads a file.
/// @param path File to read.
/// @return Content.
/// @throws None.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Finds a listed member.
/// @param members Archive listing.
/// @param name Member name.
/// @return Member or nullptr.
/// @throws None.
const ArchiveMemberInfo *member(const std::vector<ArchiveMemberInfo> &members,
                                const std::string &name)
{
    const auto found =
        std::ranges::find_if(members, [&](const ArchiveMemberInfo &info)
                             { return info.name == name || info.name == name + "/"; });
    return found == members.end() ? nullptr : &*found;
}

/// @brief Tells whether @p action throws std::runtime_error.
/// @param action Callable to run.
/// @return True when it threw.
/// @throws None.
template <typename Action>
bool throws(const Action &action)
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

/// @brief Verifies in-process tar writing, listing, extraction, and zstd streams.
/// @return Zero on success.
int main()
{
    const fs::path root = alfs::test::make_temp_dir("alfs-next-archive");
    const fs::path tree = root / "tree";
    write_file(tree / "usr/bin/tool", "#!/bin/sh\necho tool\n");
    fs::permissions(tree / "usr/bin/tool", static_cast<fs::perms>(0755));
    write_file(tree / "usr/share/doc/readme", "documentation\n");
    fs::create_symlink("tool", tree / "usr/bin/tool-link");
    fs::create_hard_link(tree / "usr/share/doc/readme", tree / "usr/share/doc/readme-again");
    write_file(tree / "usr/libexec/helper", "secret\n");
    ::chmod((tree / "usr/libexec/helper").c_str(), 04110); // owner cannot read it
    const std::string long_name(140, 'x');
    write_file(tree / "usr/lib" / long_name, "long\n");
    write_file(tree / "home/user/notes", "notes\n");
    write_file(tree / "sources/pkg-1.0.tar.xz", "not archived\n");

    const auto owner_of = [](const std::string &path)
    {
        ArchiveEntryOwner owner;
        if (path == "/home/user" || path.starts_with("/home/user/"))
        {
            owner.uid = 1000;
            owner.gid = 1000;
            owner.uname = "user";
            owner.gname = "users";
        }
        else
        {
            owner.uname = "root";
            owner.gname = "root";
        }
        return owner;
    };
    const auto skip = [](const std::string &path)
    {
        return path == "/sources";
    };

    for (const auto &[compression, suffix] :
         std::vector<std::pair<ArchiveCompression, std::string>>{
             {ArchiveCompression::None, ".tar"},
             {ArchiveCompression::Gzip, ".tar.gz"},
             {ArchiveCompression::Bzip2, ".tar.bz2"},
             {ArchiveCompression::Xz, ".tar.xz"},
             {ArchiveCompression::Zstd, ".tar.zst"}})
    {
        const fs::path archive = root / ("tree" + suffix);
        {
            TarWriter writer(archive, compression);
            writer.add_tree(tree, ".", skip, owner_of);
            writer.add_data("ALFS-BUILD.json", "{}\n");
            writer.close();
        }
        require(fs::is_regular_file(archive) &&
                    !fs::exists(root / ("." + archive.filename().string() + ".partial")),
                "the archive is renamed into place: " + suffix);

        const std::vector<ArchiveMemberInfo> members = list_archive(archive);
        require(member(members, ".") != nullptr && member(members, "./usr/bin/tool") != nullptr &&
                    member(members, "ALFS-BUILD.json") != nullptr,
                "members are named like tar -C root . " + suffix);
        require(member(members, "./sources") == nullptr &&
                    member(members, "./sources/pkg-1.0.tar.xz") == nullptr,
                "skipped trees are left out " + suffix);
        const ArchiveMemberInfo *tool = member(members, "./usr/bin/tool");
        require(tool->type == 'f' && tool->mode == 0755 && tool->uid == 0 && tool->uname == "root",
                "modes and owners are recorded " + suffix);
        const ArchiveMemberInfo *notes = member(members, "./home/user/notes");
        require(notes != nullptr && notes->uid == 1000 && notes->gid == 1000 &&
                    notes->uname == "user" && notes->gname == "users",
                "owners come from the caller, not from disk " + suffix);
        require(member(members, "./usr/bin/tool-link")->type == 'l' &&
                    member(members, "./usr/bin/tool-link")->link == "tool",
                "symlinks are kept " + suffix);
        const ArchiveMemberInfo *first_copy = member(members, "./usr/share/doc/readme");
        const ArchiveMemberInfo *second_copy = member(members, "./usr/share/doc/readme-again");
        require(first_copy != nullptr && second_copy != nullptr &&
                    (first_copy->type == 'h' || second_copy->type == 'h'),
                "hard links are stored once " + suffix);
        require(member(members, "./usr/lib/" + long_name) != nullptr,
                "long names survive " + suffix);
        require(member(members, "./usr/libexec/helper")->mode == 04110 &&
                    read_archive_member(archive, "./usr/libexec/helper") == "secret\n",
                "files without owner-read are archived with their mode " + suffix);
        require(read_archive_member(archive, "./usr/bin/tool") == "#!/bin/sh\necho tool\n" &&
                    !read_archive_member(archive, "./missing"),
                "member content can be read back " + suffix);

        const fs::path extracted = root / ("extracted" + suffix);
        fs::create_directories(extracted);
        extract_archive(archive, extracted);
        require(read_file(extracted / "usr/share/doc/readme") == "documentation\n" &&
                    fs::read_symlink(extracted / "usr/bin/tool-link") == "tool" &&
                    fs::equivalent(extracted / "usr/share/doc/readme",
                                   extracted / "usr/share/doc/readme-again") &&
                    read_file(extracted / "usr/lib" / long_name) == "long\n",
                "extraction restores files, symlinks, hard links, long names " + suffix);
    }
    struct stat helper_info{};
    require(::stat((tree / "usr/libexec/helper").c_str(), &helper_info) == 0 &&
                (helper_info.st_mode & 07777) == 04110,
            "the temporarily granted read permission is taken back");

    // A member written as a stream (zip with a data descriptor: no size in its
    // local header) keeps its data when extracted.
    if (::access("/usr/bin/zip", X_OK) == 0)
    {
        const fs::path zip_file = root / "streamed.zip";
        const std::string command =
            "printf 'streamed-data\\n' | /usr/bin/zip -q '" + zip_file.string() + "' -";
        require(std::system(command.c_str()) == 0, "zip creates a streamed member");
        const fs::path streamed = root / "streamed";
        fs::create_directories(streamed);
        extract_archive(zip_file, streamed);
        require(read_file(streamed / "-") == "streamed-data\n",
                "a member without a recorded size keeps its data");
    }

    // Unsafe members are refused and nothing escapes the destination.
    {
        const fs::path evil = root / "evil.tar.gz";
        TarWriter writer(evil, ArchiveCompression::Gzip);
        writer.add_data("../escaped", "boom\n");
        writer.close();
        fs::create_directories(root / "safe");
        require(throws([&] { extract_archive(evil, root / "safe"); }) &&
                    !fs::exists(root / "escaped"),
                "'..' members are refused");
    }
    {
        const fs::path outside = root / "outside";
        fs::create_directories(outside);
        const fs::path link_tree = root / "link-tree";
        fs::create_directories(link_tree);
        fs::create_symlink(outside, link_tree / "link");
        const fs::path evil = root / "symlink.tar";
        TarWriter writer(evil, ArchiveCompression::None);
        writer.add_path(link_tree / "link", "link", {});
        writer.add_data("link/planted", "boom\n");
        writer.close();
        fs::create_directories(root / "safe2");
        require(throws([&] { extract_archive(evil, root / "safe2"); }) &&
                    !fs::exists(outside / "planted"),
                "writing through an archived symlink is refused");
    }

    // Only tar and zip with built-in filters are read: an lrzip stream would
    // otherwise run an external `lrzip` on the host, and mtree is no source format.
    {
        const fs::path bin = root / "fake-bin";
        const fs::path marker = root / "external-program-ran";
        fs::create_directories(bin);
        write_file(bin / "lrzip", "#!/bin/sh\ntouch '" + marker.string() + "'\ncat >/dev/null\n");
        fs::permissions(bin / "lrzip", fs::perms::owner_all);
        const std::string old_path = std::getenv("PATH") != nullptr ? std::getenv("PATH") : "";
        ::setenv("PATH", (bin.string() + ":" + old_path).c_str(), 1);
        const fs::path lrzip = root / "source.tar.lrz";
        write_file(lrzip, std::string("LRZI\0\x06", 6) + std::string(64, '\0'));
        const bool refused = throws([&] { extract_archive(lrzip, root / "lrz-out"); });
        ::setenv("PATH", old_path.c_str(), 1);
        require(refused && !fs::exists(marker), "an lrzip stream must not reach a host program");

        const fs::path mtree = root / "source.mtree";
        write_file(mtree, "#mtree\n./passwd type=file contents=/etc/passwd\n");
        require(throws([&] { extract_archive(mtree, root / "mtree-out"); }) &&
                    !fs::exists(root / "mtree-out" / "passwd"),
                "an mtree description is no source archive");
    }

    // A file that ends before its recorded size fails with both sizes, and no archive appears.
    // sysfs attributes report 4096 bytes but read shorter, like a file truncated meanwhile.
    for (const fs::path &shrinking :
         {fs::path("/sys/kernel/mm/transparent_hugepage/enabled"), fs::path("/sys/power/state"),
          fs::path("/sys/kernel/uevent_seqnum")})
    {
        struct stat info{};
        if (::stat(shrinking.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
            std::cmp_less_equal(info.st_size, read_file(shrinking).size()) ||
            ::access(shrinking.c_str(), R_OK) != 0)
            continue;
        const fs::path short_archive = root / "short.tar";
        std::string message;
        {
            TarWriter writer(short_archive, ArchiveCompression::None);
            try
            {
                writer.add_path(shrinking, "./shrinking", {});
            }
            catch (const std::runtime_error &error)
            {
                message = error.what();
            }
        }
        require(message.find(shrinking.string() + " shrank from " + std::to_string(info.st_size) +
                             " to ") != std::string::npos &&
                    message.find("archived as ./shrinking") != std::string::npos,
                "a shrunk file names the file and both sizes: " + message);
        require(!fs::exists(short_archive), "an unclosed archive is removed");
        break;
    }

    // Raw zstd streams (initramfs).
    {
        const fs::path raw = root / "initramfs.cpio";
        std::string payload = "070701";
        payload.append(100000, 'a');
        write_file(raw, payload);
        const fs::path compressed = root / "initramfs.img";
        compress_file_zstd(raw, compressed);
        std::ifstream input(compressed, std::ios::binary);
        std::array<unsigned char, 4> magic{};
        input.read(reinterpret_cast<char *>(magic.data()), 4);
        require(magic == std::array<unsigned char, 4>{0x28, 0xb5, 0x2f, 0xfd},
                "zstd frames start with the zstd magic");
        require(fs::file_size(compressed) < payload.size() / 10 &&
                    decompress_file(compressed) == payload,
                "zstd streams round-trip");
    }

    ::chmod((tree / "usr/libexec/helper").c_str(), 0600);
    fs::remove_all(root);
    {
        const auto member = [](std::string name, char type)
        {
            ArchiveMemberInfo info;
            info.name = std::move(name);
            info.type = type;
            return info;
        };
        require(single_top_directory({member("./", 'd'), member("./pkg-1.0/", 'd'),
                                      member("./pkg-1.0/README", 'f')}) == "pkg-1.0",
                "Members under one directory should name it as the top directory");
        require(single_top_directory({member("pkg-1.0/src/a.c", 'f')}) == "pkg-1.0",
                "A top directory without its own member should still be found");
        require(!single_top_directory({member("catalog.xml", 'f'), member("ent/", 'd'),
                                       member("ent/isoamsa.ent", 'f')}),
                "A file at the top should leave no single top directory");
        require(!single_top_directory({member("a/", 'd'), member("b/x", 'f')}),
                "Two top directories should leave no single top directory");
        require(!single_top_directory({}), "An empty archive has no top directory");
    }
    std::cout << "Archive I/O test passed!\n";
    return 0;
}
