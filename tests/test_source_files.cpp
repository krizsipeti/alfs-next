/// @file test_source_files.cpp
/// @brief The source-file helpers (digests, safe names, artifact groups, temporary
///        siblings, atomic copies), the source archive names, and the download content
///        predicates, checked on their own with local files and byte strings instead of
///        the network.

#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DownloadContent.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::core::SourceArtifact;
using alfs::runner::add_artifact_groups;
using alfs::runner::archive_stem;
using alfs::runner::ArtifactGroup;
using alfs::runner::ArtifactGroups;
using alfs::runner::copy_file_atomically;
using alfs::runner::file_digest;
using alfs::runner::has_archive_signature;
using alfs::runner::is_archive_filename;
using alfs::runner::is_bare_archive_suffix;
using alfs::runner::is_html_content_type;
using alfs::runner::is_safe_source_filename;
using alfs::runner::looks_like_html;
using alfs::runner::unique_sibling_path;
using alfs::test::require;

/// @brief SHA-256 of "hello\n".
constexpr std::string_view kHelloSha256 =
    "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03";

/// @brief MD5 of "hello\n".
constexpr std::string_view kHelloMd5 = "b1946ac92492d2347c6235b4d2611184";

/// @brief SHA-256 of no data.
constexpr std::string_view kEmptySha256 =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

/// @brief MD5 of no data.
constexpr std::string_view kEmptyMd5 = "d41d8cd98f00b204e9800998ecf8427e";

/// @brief Size of the long digest input, one million `a`s (the FIPS 180-2 test vector),
///        which is much longer than one read buffer of file_digest().
constexpr std::size_t kLongInputSize = 1'000'000;

/// @brief SHA-256 of one million `a`s.
constexpr std::string_view kLongSha256 =
    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";

/// @brief MD5 of one million `a`s.
constexpr std::string_view kLongMd5 = "7707d6ae4e027c70eea2a935c2296f21";

/// @brief A yes-or-no question about some bytes, such as is_archive_filename().
using BytePredicate = bool (*)(std::string_view);

/// @brief Writes a file, replacing what it held.
/// @param path File to write.
/// @param content Bytes to store.
/// @return @p path.
/// @throws std::runtime_error If the file cannot be written.
fs::path write_file(const fs::path &path, std::string_view content)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    if (!output)
        throw std::runtime_error("Unable to write " + path.string());
    return path;
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Its bytes; empty when it cannot be read.
/// @throws None.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Runs an action that should fail with std::runtime_error.
/// @param action Action to run.
/// @return The exception's message, or nothing when the action returned normally.
/// @throws Any exception of @p action that is not a std::runtime_error.
std::optional<std::string> runtime_error_of(const std::function<void()> &action)
{
    try
    {
        action();
    }
    catch (const std::runtime_error &error)
    {
        return error.what();
    }
    return std::nullopt;
}

/// @brief Spells bytes for a failure message, each byte outside printable ASCII as `\xNN`.
/// @param bytes Bytes to spell.
/// @return The printable spelling.
/// @throws None.
std::string printable(std::string_view bytes)
{
    std::string text;
    for (const char byte : bytes)
    {
        const auto value = static_cast<unsigned char>(byte);
        if (value >= 0x20 && value < 0x7F)
            text += byte;
        else
            text += std::format("\\x{:02X}", value);
    }
    return text;
}

/// @brief Requires a predicate to give the same answer for every input.
/// @param predicate Predicate under test.
/// @param inputs Inputs to check.
/// @param expected Answer every input must get.
/// @param message What is expected; a failure adds the input that got the other answer.
/// @param where Call site, filled in by the compiler.
/// @throws std::runtime_error `<file>:<line>: <message> (input "<input>")` for the first
///         input that does not get @p expected.
void require_answer(BytePredicate predicate, std::initializer_list<std::string_view> inputs,
                    bool expected, std::string_view message,
                    const std::source_location where = std::source_location::current())
{
    for (const std::string_view input : inputs)
        require(predicate(input) == expected,
                std::string(message) + " (input \"" + printable(input) + "\")", where);
}

/// @brief Lists what copy_file_atomically() may have left behind in a directory.
/// @param directory Directory to inspect.
/// @return Names of the entries named like its temporary files (`<destination>.tmp-...`).
/// @throws std::filesystem::filesystem_error If the directory cannot be listed.
std::vector<std::string> temporaries_in(const fs::path &directory)
{
    std::vector<std::string> names;
    for (const fs::directory_entry &entry : fs::directory_iterator(directory))
    {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp-") != std::string::npos)
            names.push_back(name);
    }
    return names;
}

/// @brief Tells whether a text is a non-empty run of decimal digits.
/// @param text Text to inspect.
/// @return True for digits only.
/// @throws None.
bool is_decimal(std::string_view text)
{
    return !text.empty() &&
           std::ranges::all_of(text, [](char ch) { return ch >= '0' && ch <= '9'; });
}

/// @brief Hashes regular files with sha256 and md5, and refuses what it cannot hash.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_file_digest(const fs::path &root)
{
    const fs::path hello = write_file(root / "digest-hello.txt", "hello\n");
    require(file_digest(hello, "sha256") == kHelloSha256 && file_digest(hello, "md5") == kHelloMd5,
            "sha256 and md5 give the lowercase hexadecimal digest");
    require(file_digest(hello, "SHA256") == kHelloSha256 && file_digest(hello, "mD5") == kHelloMd5,
            "the algorithm name is accepted in any case");
    const fs::path empty = write_file(root / "digest-empty.txt", "");
    require(file_digest(empty, "sha256") == kEmptySha256 && file_digest(empty, "md5") == kEmptyMd5,
            "an empty file has the digest of no data");
    const fs::path long_file =
        write_file(root / "digest-long.txt", std::string(kLongInputSize, 'a'));
    require(file_digest(long_file, "Sha256") == kLongSha256 &&
                file_digest(long_file, "MD5") == kLongMd5,
            "a file much longer than one read buffer is hashed whole");

    for (const std::string_view algorithm : {"sha1", "SHA-256", ""})
    {
        require(runtime_error_of([&] { static_cast<void>(file_digest(hello, algorithm)); }) ==
                    "Unsupported checksum algorithm '" + std::string(algorithm) + "'.",
                "an unsupported algorithm throws, naming it as given");
    }
    const fs::path missing = root / "digest-missing.txt";
    require(runtime_error_of([&] { static_cast<void>(file_digest(missing, "sha256")); }) ==
                "Unable to read source file for checksum: " + missing.string(),
            "a file that cannot be opened throws, naming it");

    // Reading a directory fails with libstdc++ but may give no data with libc++, and a device
    // may give data without end: such files are refused before anything is read.
    const fs::path directory = root / "digest-directory";
    fs::create_directories(directory);
    const fs::path directory_link = root / "digest-directory-link";
    fs::create_directory_symlink(directory, directory_link);
    const fs::path fifo = root / "digest-fifo";
    require(::mkfifo(fifo.c_str(), 0600) == 0, "a FIFO can be made for the test");
    for (const fs::path &path : {directory, directory_link, fifo, fs::path("/dev/null")})
    {
        require(runtime_error_of([&] { static_cast<void>(file_digest(path, "md5")); }) ==
                    "Source file for checksum is not a regular file: " + path.string(),
                "a directory (also through a link), a FIFO without a writer, and a device are "
                "refused, not read: " +
                    path.string());
    }
    const fs::path hello_link = root / "digest-hello-link";
    fs::create_symlink(hello, hello_link);
    require(file_digest(hello_link, "sha256") == kHelloSha256,
            "a symbolic link to a regular file is followed");
}

/// @brief Accepts a single file name and refuses empty, `.`, `..`, separator, and NUL names,
///        and a name that is only an archive suffix.
/// @throws std::runtime_error If a check fails.
void test_safe_source_filename()
{
    using namespace std::string_view_literals;
    require_answer(
        is_safe_source_filename,
        {"gcc-14.2.0.tar.xz", "bash-5.2.37-upstream_fixes-1.patch", "certdata.txt", ".hidden", "x"},
        true, "an ordinary name, a leading dot included, is a safe single component");
    require_answer(is_safe_source_filename, {"", "."}, false, "an empty name and `.` are refused");
    require_answer(is_safe_source_filename,
                   {"..", "...", "..fix.patch", "fix.patch..", "gcc-14.2.0..tar.xz"}, false,
                   "a name containing `..` anywhere is refused");
    require_answer(is_safe_source_filename, {"/", "/etc/passwd", "sub/fix.patch", "fix.patch/"},
                   false, "a name containing `/` is refused");
    require_answer(is_safe_source_filename, {"\\", "sub\\fix.patch", "\\fix.patch"}, false,
                   "a name containing `\\` is refused");
    require_answer(is_safe_source_filename, {"\0"sv, "fix.patch\0"sv, "fix\0.patch"sv}, false,
                   "a name containing a NUL byte is refused");
    require_answer(is_safe_source_filename,
                   {".zip", ".ZIP", ".tar.gz", ".tbz2", ".TBZ2", ".tar.lzma"}, false,
                   "a name that is only an archive suffix, whose stem is empty, is refused; "
                   ".tbz2 and .tar.lzma match the recipe check's list");
    require_answer(is_safe_source_filename, {"flat-1.0.zip", "FLAT-2.0.ZIP", "zlib-1.3.1.tar.gz"},
                   true, "the same suffixes after a name are safe");
}

/// @brief Groups artifacts by file name in plan order, across calls, skipping unnamed ones.
/// @throws std::runtime_error If a check fails.
void test_add_artifact_groups()
{
    const std::vector<SourceArtifact> first_node = {
        {.url = "https://example.org/gcc-14.2.0.tar.xz",
         .filename = "gcc-14.2.0.tar.xz",
         .hash_algo = "md5",
         .checksum = std::string(kHelloMd5)},
        {.url = "https://example.org/fix.patch", .filename = "fix.patch"},
        {.url = "https://example.org/download?id=7"},
        {.url = "https://mirror.example.org/gcc-14.2.0.tar.xz",
         .filename = "gcc-14.2.0.tar.xz",
         .hash_algo = "sha256",
         .checksum = std::string(kHelloSha256)}};
    ArtifactGroups groups;
    add_artifact_groups(first_node, groups);
    require(groups.size() == 2 && !groups.contains(""),
            "an artifact without a file name is skipped");
    require(groups.at("gcc-14.2.0.tar.xz") == ArtifactGroup{&first_node.at(0), &first_node.at(3)},
            "artifacts naming one file share its group in plan order, each URL and checksum kept");
    require(groups.at("fix.patch") == ArtifactGroup{&first_node.at(1)},
            "a file named once has a group of one");

    const std::vector<SourceArtifact> second_node = {
        {.filename = "fix.patch", .hash_algo = "md5", .checksum = std::string(kHelloMd5)},
        {.url = "https://example.org/zlib-1.3.1.tar.xz", .filename = "zlib-1.3.1.tar.xz"}};
    add_artifact_groups(second_node, groups);
    require(groups.size() == 3 &&
                groups.at("gcc-14.2.0.tar.xz") ==
                    ArtifactGroup{&first_node.at(0), &first_node.at(3)} &&
                groups.at("fix.patch") == ArtifactGroup{&first_node.at(1), &second_node.at(0)} &&
                groups.at("zlib-1.3.1.tar.xz") == ArtifactGroup{&second_node.at(1)},
            "a later call extends the groups after what they already hold");
    add_artifact_groups({}, groups);
    require(groups.size() == 3, "no artifacts leave the groups as they were");
}

/// @brief Names a new temporary sibling on every call, also from several threads at once.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_unique_sibling_path(const fs::path &root)
{
    const fs::path destination = root / "gcc-14.2.0.tar.xz";
    const std::string pid = std::to_string(getpid());
    const std::string part_prefix = destination.string() + ".part-" + pid + "-";
    const fs::path first = unique_sibling_path(destination, "part");
    const fs::path second = unique_sibling_path(destination, "part");
    require(first.string().starts_with(part_prefix) &&
                is_decimal(first.string().substr(part_prefix.size())),
            "the temporary path is <destination>.<tag>-<pid>-<sequence>");
    require(second.string().starts_with(part_prefix) &&
                is_decimal(second.string().substr(part_prefix.size())) && first != second,
            "the next call gives another sequence number");
    require(first.parent_path() == destination.parent_path(),
            "the temporary path is beside the destination");
    require(unique_sibling_path(destination, "tmp")
                .string()
                .starts_with(destination.string() + ".tmp-" + pid + "-"),
            "the tag is the middle part of the name");

    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kCallsPerThread = 250;
    std::vector<std::vector<fs::path>> names(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (std::vector<fs::path> &thread_names : names)
    {
        workers.emplace_back(
            [&thread_names, &destination]
            {
                for (std::size_t call = 0; call < kCallsPerThread; ++call)
                    thread_names.push_back(unique_sibling_path(destination, "part"));
            });
    }
    for (std::thread &worker : workers)
        worker.join();
    std::set<fs::path> distinct;
    for (const std::vector<fs::path> &thread_names : names)
        distinct.insert(thread_names.begin(), thread_names.end());
    require(distinct.size() == kThreads * kCallsPerThread,
            "threads asking at the same time never get the same path");
}

/// @brief Copies through a temporary sibling that replaces the destination, and leaves no
///        temporary file behind, whether the copy works or fails.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_copy_file_atomically(const fs::path &root)
{
    using namespace std::string_literals;
    const fs::path directory = root / "copy";
    fs::create_directories(directory);
    const std::string content = "line\n\0binary\xFF end"s;
    const fs::path source = write_file(directory / "source.tar.xz", content);

    const fs::path fresh = directory / "fresh.tar.xz";
    copy_file_atomically(source, fresh);
    require(read_file(fresh) == content && read_file(source) == content,
            "a new destination gets the source's bytes and the source is unchanged");
    const fs::path existing = write_file(directory / "existing.tar.xz", std::string(4096, 'x'));
    copy_file_atomically(source, existing);
    require(read_file(existing) == content, "an existing, longer destination is replaced whole");
    const fs::path target = write_file(directory / "target.txt", "keep\n");
    const fs::path link = directory / "link.tar.xz";
    fs::create_symlink(target, link);
    copy_file_atomically(source, link);
    require(!fs::is_symlink(link) && read_file(link) == content && read_file(target) == "keep\n",
            "a symbolic link at the destination is replaced, and its target left alone");
    require(temporaries_in(directory).empty(), "a successful copy leaves no temporary file");

    const fs::path missing = directory / "missing.tar.xz";
    const std::optional<std::string> copy_error =
        runtime_error_of([&] { copy_file_atomically(missing, existing); });
    require(copy_error.has_value() && copy_error->starts_with("Unable to copy " + missing.string() +
                                                              " to " + existing.string() + ".tmp-"),
            "a missing source throws, naming it and the temporary sibling");
    require(read_file(existing) == content, "a failed copy leaves the destination as it was");
    const fs::path absent = directory / "absent";
    const std::optional<std::string> directory_error =
        runtime_error_of([&] { copy_file_atomically(source, absent / "file.tar.xz"); });
    require(directory_error.has_value() && !fs::exists(absent),
            "a destination in a missing directory throws and creates nothing");
    const fs::path occupied = directory / "occupied";
    fs::create_directories(occupied / "kept");
    const std::optional<std::string> rename_error =
        runtime_error_of([&] { copy_file_atomically(source, occupied); });
    require(rename_error.has_value() && rename_error->starts_with("Unable to atomically replace " +
                                                                  occupied.string() + ": "),
            "a directory at the destination cannot be replaced by the copied file");
    require(fs::is_directory(occupied / "kept"), "the directory at the destination stays");
    require(temporaries_in(directory).empty(), "a failed copy or rename leaves no temporary file");
}

/// @brief Recognizes the listed archive suffixes in any case, and no other name: the names
///        that the download check holds to a signature and that the build extracts.
/// @throws std::runtime_error If a check fails.
void test_archive_filename()
{
    require_answer(is_archive_filename,
                   {"gcc-14.2.0.tar.xz", "pkg-1.0.txz", "zlib-1.3.1.tar.gz", "tzdata2024b.tgz",
                    "bzip2-1.0.8.tar.bz2", "zstd-1.5.6.tar.zst", "ed-1.20.2.tar.lz", "plain.tar",
                    "docbook-xml-4.5.zip"},
                   true, "every listed suffix names an archive");
    require_answer(is_archive_filename,
                   {"GCC-14.2.0.TAR.XZ", "PKG-1.0.TXZ", "Zlib-1.3.1.Tar.Gz", "TZDATA.TGZ",
                    "ED-1.20.2.TAR.LZ", "FONTS.ZIP"},
                   true, "the suffix is matched in any case");
    require_answer(is_archive_filename, {"", "fix.patch", "certdata.txt", "gzip", "guitar"}, false,
                   "a name without an archive suffix, dot included, is no archive");
    require_answer(is_archive_filename, {"gcc-14.2.0.tar.xz.sig", "gcc-14.2.0.tar.xz.part"}, false,
                   "an archive suffix that does not end the name does not count");
    require_answer(is_archive_filename,
                   {"data.xz", "data.gz", "data.lz", "pkg.tar.lzma", "x.tar.Z"}, false,
                   "a single compressed file and an unlisted suffix are no archive");
}

/// @brief Removes exactly the suffix is_archive_filename() matches, in any case.
/// @throws std::runtime_error If a check fails.
void test_archive_stem()
{
    const std::initializer_list<std::pair<std::string_view, std::string_view>> stems = {
        {"docbook-xml-4.5.zip", "docbook-xml-4.5"},
        {"gcc-14.2.0.tar.xz", "gcc-14.2.0"},
        {"pkg-1.0.txz", "pkg-1.0"},
        {"tzdata2024b.tgz", "tzdata2024b"},
        {"ed-1.20.2.tar.lz", "ed-1.20.2"},
        {"plain.tar", "plain"},
        {"FLAT-1.0.ZIP", "FLAT-1.0"},
        {"Pkg-1.0.Tar.Gz", "Pkg-1.0"},
        {".zip", ""},
        {".TAR.GZ", ""},
        {"fix.patch", "fix.patch"},
        {"data.xz", "data.xz"},
        {"gcc-14.2.0.tar.xz.sig", "gcc-14.2.0.tar.xz.sig"}};
    for (const auto &[name, stem] : stems)
    {
        require(archive_stem(name) == stem,
                "the stem of " + std::string(name) + " is " + std::string(stem));
        require(is_archive_filename(name) == (stem != name),
                "a name loses a suffix exactly when it is an archive name: " + std::string(name));
    }
}

/// @brief Recognizes a name that is one listed archive suffix and nothing else, in any case:
///        the names whose stem is empty.
/// @throws std::runtime_error If a check fails.
void test_bare_archive_suffix()
{
    require_answer(is_bare_archive_suffix,
                   {".tar.xz", ".txz", ".tar.gz", ".tgz", ".tar.bz2", ".tar.zst", ".tar.lz", ".tar",
                    ".zip", ".ZIP", ".Tar.Gz", ".tbz2", ".TBZ2", ".tar.lzma"},
                   true,
                   "every listed suffix on its own, in any case, is a bare suffix, .tbz2 and "
                   ".tar.lzma included though they are no archive file names here");
    require_answer(is_bare_archive_suffix,
                   {"flat-1.0.zip", "FLAT-2.0.ZIP", "zlib-1.3.1.tar.gz", "x.zip", ".hidden.zip"},
                   false, "a suffix after a name is no bare suffix");
    require_answer(is_bare_archive_suffix, {"", "zip", "tar.gz", ".gz", ".zip.sig", ".config"},
                   false, "a name that no listed suffix ends is no bare suffix");
}

/// @brief Accepts each documented magic at the very start, and `ustar` at offset 257.
/// @throws std::runtime_error If a check fails.
void test_archive_signature()
{
    using namespace std::string_view_literals;
    require_answer(has_archive_signature,
                   {"\xFD\x37\x7A\x58\x5A\x00"sv, "\x1F\x8B"sv, "BZh"sv, "\x28\xB5\x2F\xFD"sv,
                    "LZIP"sv, "PK\x03\x04"sv},
                   true, "each magic alone is a signature");
    require_answer(
        has_archive_signature,
        {""sv, "\xFD\x37\x7A\x58\x5A"sv, "\x1F"sv, "BZ"sv, "\x28\xB5\x2F"sv, "LZI"sv, "PK\x03"sv},
        false, "a magic cut short is no signature");
    require_answer(has_archive_signature,
                   {" \x1F\x8B"sv, "xBZh91"sv, "\n\x28\xB5\x2F\xFD"sv, "xLZIP"sv, "lzip"sv,
                    "<html>PK\x03\x04"sv},
                   false, "a magic counts only at the start, and in its own case");

    std::string tar_head(262, '\0');
    tar_head.replace(257, 5, "ustar");
    require(has_archive_signature(tar_head),
            "`ustar` at offset 257 of a 262-byte head marks a tar header");
    require(!has_archive_signature(std::string_view(tar_head).substr(0, 261)),
            "a head that ends inside the `ustar` magic is too short for a tar header");
    std::string posix_header(512, '\0'); // magic "ustar\0", then version "00"
    posix_header.replace(257, 5, "ustar");
    posix_header.replace(263, 2, "00");
    std::string gnu_header(512, '\0'); // magic and version "ustar  \0" (old GNU format)
    gnu_header.replace(257, 7, "ustar  ");
    require(has_archive_signature(posix_header) && has_archive_signature(gnu_header),
            "POSIX and GNU tar headers both count");
    std::string shifted(512, '\0');
    shifted.replace(258, 5, "ustar");
    require(!has_archive_signature(shifted), "`ustar` away from offset 257 is no tar header");
}

/// @brief Finds an HTML start behind the prologue a page may open with, in any case.
/// @throws std::runtime_error If a check fails.
void test_looks_like_html()
{
    require_answer(looks_like_html,
                   {"<html>", "<HTML lang='en'>", "<head>", "<body class='x'>", "<!DOCTYPE html>",
                    "<!doctype HTML PUBLIC '-//W3C//DTD HTML 4.01//EN'>", "<!DocType Html>",
                    "<html/>", "<body\n>", "<html"},
                   true,
                   "an HTML start counts in any case when `>`, `/`, white space, or the end of "
                   "the head ends its name");
    require_answer(looks_like_html,
                   {"<!DOCTYPE  html>", "<!DOCTYPE\nhtml>", "<!doctype \r\n\t HTML PUBLIC>",
                    "<!DOCTYPE\n  html>\n<html lang='en'>", "<!DOCTYPE\fhtml"},
                   true,
                   "one or more white space characters, line breaks included, may separate "
                   "`<!DOCTYPE` and `html`");
    require_answer(looks_like_html,
                   {"<htmlx>", "<header>", "<bodyguard>", "<!DOCTYPE html5>", "<!DOCTYPE svg>",
                    "<!DOCTYPEhtml>", "<!DOCTYPE\n\nhtml5>", "<!DOCTYPE  svg>", "<!DOCTYPE ",
                    "<title>Not Found</title>"},
                   false,
                   "another tag name, a doctype naming something else, or one without white "
                   "space before `html` is no HTML start");
    require_answer(looks_like_html,
                   {" \t\r\n<html>", "\xEF\xBB\xBF<html>", "\xEF\xBB\xBF\n<!DOCTYPE html>",
                    "<?xml version='1.0'?>\n<html xmlns='http://www.w3.org/1999/xhtml'>",
                    "<?xml-stylesheet href='style.css'?>\n<html>",
                    "<?php header('Status: 403'); ?>\n<!DOCTYPE html>",
                    "<!-- generated -->\n<!DOCTYPE html>",
                    "\xEF\xBB\xBF <?xml version='1.0'?>\n<!-- a --><!-- b -->\n<head>"},
                   true,
                   "a BOM, white space, processing instructions (an XML declaration or any other "
                   "`<?...?>`), and comments before the start are skipped");
    require_answer(looks_like_html,
                   {"", "\xEF\xBB\xBF", "Not Found\n", "diff -Naur a b\n", "text <html>"}, false,
                   "a head that does not open with an HTML start is no HTML page");
    require_answer(looks_like_html,
                   {"<!-- <html> -->\nplain text", "<!-- cut off <html>",
                    "<?xml version='1.0' <html>",
                    "<?xml version='1.0'?>\n<svg xmlns='http://www.w3.org/2000/svg'>",
                    "<?xml-stylesheet href='style.css'?>\n<svg>"},
                   false,
                   "an HTML start inside a comment or after an unterminated prologue does not "
                   "count, and other XML is no HTML page");
}

/// @brief Recognizes the HTML media types in any case, with parameters and white space.
/// @throws std::runtime_error If a check fails.
void test_html_content_type()
{
    require_answer(is_html_content_type,
                   {"text/html", "TEXT/HTML", "text/html; charset=utf-8",
                    "Text/Html;charset=ISO-8859-1", "text/html ; charset=utf-8", " text/html",
                    "application/xhtml+xml", "Application/XHTML+XML; charset=utf-8"},
                   true,
                   "text/html and application/xhtml+xml count in any case, with parameters and "
                   "white space");
    require_answer(is_html_content_type,
                   {"", "text/plain", "text/htmlx", "application/xml", "application/octet-stream",
                    "application/x-xz"},
                   false, "another media type is not HTML");
}
} // namespace

/// @brief Runs the checks of the source-file helpers and the download content predicates.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const alfs::test::TempDir root("alfs-next-source-files");
    cases.run("file_digest", [&] { test_file_digest(root.path()); });
    cases.run("safe_source_filename", test_safe_source_filename);
    cases.run("add_artifact_groups", test_add_artifact_groups);
    cases.run("unique_sibling_path", [&] { test_unique_sibling_path(root.path()); });
    cases.run("copy_file_atomically", [&] { test_copy_file_atomically(root.path()); });
    cases.run("archive_filename", test_archive_filename);
    cases.run("archive_stem", test_archive_stem);
    cases.run("bare_archive_suffix", test_bare_archive_suffix);
    cases.run("archive_signature", test_archive_signature);
    cases.run("looks_like_html", test_looks_like_html);
    cases.run("html_content_type", test_html_content_type);
    return cases.finish();
}
