#include "alfs/runner/ArchiveIO.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
using alfs::test::require;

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

/// @brief Compression the wrapped filter registrations play as not built in; empty for none.
std::string unbuilt_filter;
/// @brief Program a filter played as not built in decodes with.
std::string external_decompressor;

/// @brief Registers a read filter, or plays a libarchive built without its library.
///
/// @details Without zlib, libbz2, liblzma or libzstd, libarchive still
/// registers the filter, but decodes by running a host program and returns
/// ARCHIVE_WARN. This does the same with external_decompressor, for the
/// filter's magic number (for any data when there is none, as for lzma).
///
/// @param reader Reader to register the filter on.
/// @param name Filter name, as ArchiveIO's messages give it.
/// @param magic First bytes of a stream in this compression.
/// @param real libarchive's own registration call.
/// @return What @p real returns, or ARCHIVE_WARN when played as not built in.
/// @throws None.
int register_filter(struct archive *reader, std::string_view name, std::string_view magic,
                    int (*real)(struct archive *))
{
    if (name != unbuilt_filter)
        return real(reader);
    archive_read_support_filter_program_signature(reader, external_decompressor.c_str(),
                                                  magic.data(), magic.size());
    return ARCHIVE_WARN;
}

/// @brief Writes a tar archive with one member through a libarchive write filter.
/// @param path Archive to create.
/// @param add_filter libarchive's call that adds the compression.
/// @throws std::runtime_error If libarchive cannot write the archive.
void write_compressed_tar(const fs::path &path, int (*add_filter)(struct archive *))
{
    const std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(archive_write_new(),
                                                                                archive_write_free);
    const std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    if (!writer || !entry)
        throw std::runtime_error("cannot allocate a libarchive writer");
    const std::string data = "readme\n";
    archive_entry_set_pathname(entry.get(), "pkg-1.0/README");
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0644);
    archive_entry_set_size(entry.get(), static_cast<la_int64_t>(data.size()));
    if (add_filter(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_pax_restricted(writer.get()) != ARCHIVE_OK ||
        archive_write_open_filename(writer.get(), path.c_str()) != ARCHIVE_OK ||
        archive_write_header(writer.get(), entry.get()) != ARCHIVE_OK ||
        archive_write_data(writer.get(), data.data(), data.size()) !=
            static_cast<la_ssize_t>(data.size()) ||
        archive_write_close(writer.get()) != ARCHIVE_OK)
        throw std::runtime_error("cannot write " + path.string());
}

/// @brief Extracts an archive into a new directory.
/// @param archive Archive file.
/// @param destination Directory to create and extract into.
/// @return The error message, or an empty string when the extraction succeeded.
/// @throws None.
std::string extraction_error(const fs::path &archive, const fs::path &destination)
{
    try
    {
        fs::create_directories(destination);
        extract_archive(archive, destination);
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return "";
}

/// @brief Checks that a read filter the linked libarchive lacks runs no program.
///
/// @details Plays a libarchive built without the library for each filter in
/// turn (see register_filter): an archive in that compression is refused,
/// naming the missing built-in support, without running the external
/// decompressor, while archives in the other compressions still extract.
///
/// @param root Scratch directory to create.
/// @throws std::runtime_error If a check fails.
void check_unbuilt_filters(const fs::path &root)
{
    const std::vector<std::pair<std::string, int (*)(struct archive *)>> compressions = {
        {"gzip", archive_write_add_filter_gzip},
        {"bzip2", archive_write_add_filter_bzip2},
        {"xz", archive_write_add_filter_xz},
        {"lzma", archive_write_add_filter_lzma},
        {"lzip", archive_write_add_filter_lzip},
        {"zstd", archive_write_add_filter_zstd},
        {"compress", archive_write_add_filter_compress}};
    const fs::path marker = root / "external-decompressor-ran";
    external_decompressor = (root / "external-decompressor").string();
    write_file(external_decompressor, "#!/bin/sh\ntouch '" + marker.string() + "'\ncat\n");
    fs::permissions(external_decompressor, fs::perms::owner_all);
    for (const auto &[name, add_filter] : compressions)
    {
        write_compressed_tar(root / ("source.tar." + name), add_filter);
        const fs::path out = root / ("built-in-" + name);
        require(extraction_error(root / ("source.tar." + name), out).empty() &&
                    read_file(out / "pkg-1.0/README") == "readme\n",
                "a built-in " + name + " filter reads its archive");
    }

    for (const auto &unbuilt : compressions)
    {
        unbuilt_filter = unbuilt.first;
        for (const auto &compression : compressions)
        {
            const std::string &name = compression.first;
            const fs::path out = root / std::format("without-{}-{}", unbuilt_filter, name);
            const std::string message = extraction_error(root / ("source.tar." + name), out);
            if (name != unbuilt_filter)
                require(message.empty() && read_file(out / "pkg-1.0/README") == "readme\n",
                        std::format("without built-in {}, a {} archive still extracts: {}",
                                    unbuilt_filter, name, message));
            else
                require(message.find(std::format("it is {0}-compressed, and the linked "
                                                 "libarchive lacks built-in {0} support",
                                                 name)) != std::string::npos &&
                            fs::is_empty(out),
                        std::format("a {} archive without built-in support names it: {}", name,
                                    message));
        }
        require(!fs::exists(marker), "without built-in " + unbuilt_filter + ", no program runs");
    }

    // Listing an archive and decompressing a raw stream are refused the same way.
    unbuilt_filter = "zstd";
    write_file(root / "initramfs.cpio", "070701");
    compress_file_zstd(root / "initramfs.cpio", root / "initramfs.img");
    std::string message;
    try
    {
        (void)decompress_file(root / "initramfs.img");
    }
    catch (const std::runtime_error &error)
    {
        message = error.what();
    }
    require(message.find("lacks built-in zstd support") != std::string::npos,
            "a raw zstd stream does not come back still compressed: " + message);
    require(throws([&] { (void)list_archive(root / "source.tar.zstd"); }) && !fs::exists(marker),
            "a zstd archive is not listed without built-in zstd");
    unbuilt_filter.clear();
}
} // namespace

// tests/CMakeLists.txt links this test with --wrap=archive_read_support_filter_<name>:
// ArchiveIO's registrations come here, and __real_<function> is libarchive's.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C"
{
    int __real_archive_read_support_filter_gzip(struct archive *reader);
    int __real_archive_read_support_filter_bzip2(struct archive *reader);
    int __real_archive_read_support_filter_xz(struct archive *reader);
    int __real_archive_read_support_filter_lzma(struct archive *reader);
    int __real_archive_read_support_filter_lzip(struct archive *reader);
    int __real_archive_read_support_filter_zstd(struct archive *reader);
    int __real_archive_read_support_filter_compress(struct archive *reader);

    /// @brief Registers gzip on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_gzip(struct archive *reader)
    {
        return register_filter(reader, "gzip", "\x1f\x8b", __real_archive_read_support_filter_gzip);
    }

    /// @brief Registers bzip2 on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_bzip2(struct archive *reader)
    {
        return register_filter(reader, "bzip2", "BZh", __real_archive_read_support_filter_bzip2);
    }

    /// @brief Registers xz on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_xz(struct archive *reader)
    {
        return register_filter(reader, "xz", {"\xfd\x37\x7a\x58\x5a\x00", 6},
                               __real_archive_read_support_filter_xz);
    }

    /// @brief Registers lzma on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_lzma(struct archive *reader)
    {
        return register_filter(reader, "lzma", {}, __real_archive_read_support_filter_lzma);
    }

    /// @brief Registers lzip on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_lzip(struct archive *reader)
    {
        return register_filter(reader, "lzip", "LZIP", __real_archive_read_support_filter_lzip);
    }

    /// @brief Registers zstd on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_zstd(struct archive *reader)
    {
        return register_filter(reader, "zstd", "\x28\xb5\x2f\xfd",
                               __real_archive_read_support_filter_zstd);
    }

    /// @brief Registers compress on @p reader, or plays it as not built in (see register_filter).
    /// @param reader Reader to register the filter on.
    /// @return libarchive's status, or ARCHIVE_WARN when played as not built in.
    /// @throws None.
    int __wrap_archive_read_support_filter_compress(struct archive *reader)
    {
        return register_filter(reader, "compress", "\x1f\x9d",
                               __real_archive_read_support_filter_compress);
    }
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)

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

    // A filter a system libarchive lacks never starts an external decompressor.
    check_unbuilt_filters(root / "unbuilt");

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
