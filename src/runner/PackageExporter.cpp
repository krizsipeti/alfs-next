#include "alfs/runner/PackageExporter.hpp"

#include "alfs/core/CpuPreset.hpp"
#include "alfs/runner/ArchiveIO.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief RAII guard that removes a temporary staging directory on scope exit.
struct StagingDirectory
{
    std::filesystem::path path;

    /// @brief Creates a unique staging directory under `parent`.
    ///
    /// @param parent Parent directory for staging.
    /// @throws std::runtime_error If directory creation fails.
    explicit StagingDirectory(const std::filesystem::path &parent)
    {
        std::filesystem::create_directories(parent);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = parent / (".alfs-pkg-" + std::to_string(static_cast<long long>(getpid())) + "-" +
                         std::to_string(stamp));
        std::filesystem::create_directories(path);
    }

    StagingDirectory(const StagingDirectory &) = delete;
    StagingDirectory &operator=(const StagingDirectory &) = delete;
    StagingDirectory(StagingDirectory &&) = delete;
    StagingDirectory &operator=(StagingDirectory &&) = delete;

    ~StagingDirectory()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

/// @brief Sanitizes a node_id into a lowercase package name ([a-z0-9+.-]).
///
/// @param node_id Package node identifier.
/// @return Sanitized package name.
/// @throws None.
std::string sanitize_pkg_name(std::string_view node_id)
{
    std::string out;
    out.reserve(node_id.size());
    for (const unsigned char ch : node_id)
    {
        const auto lower = static_cast<unsigned char>(std::tolower(ch));
        if (std::isalnum(lower) != 0 || lower == '+' || lower == '.' || lower == '-')
            out.push_back(static_cast<char>(lower));
        else
            out.push_back('-');
    }
    return out.empty() ? "package" : out;
}

/// @brief Infers an upstream version string from PackageNode metadata.
///
/// @param node PackageNode metadata.
/// @return Inferred version string, defaulting to "0.1.0".
/// @throws None.
std::string infer_package_version(const core::PackageNode &node)
{
    if (!node.version.empty())
        return node.version;

    static const std::regex ver_regex(R"(-([0-9]+(?:\.[0-9]+)*(?:[a-zA-Z0-9+.~-]*)?))");
    std::smatch match;
    if (std::regex_search(node.name, match, ver_regex) && match.size() > 1)
        return match[1].str();

    for (const auto &archive : node.artifacts)
    {
        if (archive.is_patch || archive.filename.find(".patch") != std::string::npos)
            continue;
        std::string stem = archive.filename;
        for (const std::string_view ext :
             {".tar.xz", ".tar.gz", ".tar.bz2", ".tar.zst", ".tgz", ".zip"})
        {
            if (stem.ends_with(ext))
            {
                stem.erase(stem.size() - ext.size());
                break;
            }
        }
        if (std::regex_search(stem, match, ver_regex) && match.size() > 1)
            return match[1].str();
    }
    return "0.1.0";
}

/// @brief Makes a version safe for file names and package metadata.
///
/// @details Keeps letters, digits, `.`, `+`, `~`, and `-`; anything else
/// (`/`, whitespace, a newline that would add a control field) becomes `.`.
/// Debian and pacman versions start with a digit, so one is put in front
/// when needed.
/// @param version Inferred version.
/// @return Safe version text, "0.1.0" when nothing is left.
/// @throws None.
std::string sanitize_version(std::string_view version)
{
    std::string out;
    for (const char character : version)
    {
        const bool kept = std::isalnum(static_cast<unsigned char>(character)) != 0 ||
                          std::string_view(".+~-").find(character) != std::string_view::npos;
        out.push_back(kept ? character : '.');
    }
    if (out.find_first_not_of(".+~-") == std::string::npos)
        return "0.1.0";
    if (std::isdigit(static_cast<unsigned char>(out.front())) == 0)
        out.insert(0, "0");
    return out;
}

/// @brief Makes an architecture name safe for file names and metadata.
/// @param arch Target architecture (`x86_64`, `aarch64`).
/// @return Letters, digits, `_`, and `-` only; "unknown" when nothing is left.
/// @throws None.
std::string sanitize_arch(std::string_view arch)
{
    std::string out;
    for (const char character : arch)
    {
        if (std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_' ||
            character == '-')
            out.push_back(character);
    }
    return out.empty() ? "unknown" : out;
}

/// @brief Makes text safe for one line of a control file or `.PKGINFO`.
/// @param text Free text such as a description.
/// @return The text with control characters replaced by spaces.
/// @throws None.
std::string single_line(std::string_view text)
{
    std::string out(text);
    for (char &character : out)
    {
        if (static_cast<unsigned char>(character) < 0x20 || character == 0x7f)
            character = ' ';
    }
    return out;
}

/// @brief Tells whether a manifest path stays inside the rootfs.
/// @param path Manifest path (absolute in the target system).
/// @return False for a `..` component.
/// @throws None.
bool is_contained_manifest_path(std::string_view path)
{
    return std::ranges::none_of(std::filesystem::path(path),
                                [](const std::filesystem::path &component)
                                { return component == ".."; });
}

/// @brief Maps target_arch to Debian architecture naming.
///
/// @param target_arch Target architecture string.
/// @return Debian architecture string.
/// @throws None.
std::string map_deb_arch(std::string_view target_arch)
{
    if (target_arch == "x86_64")
        return "amd64";
    if (target_arch == "aarch64")
        return "arm64";
    // Debian's one 32-bit x86 architecture covers every processor class.
    if (core::is_x86_32_arch(target_arch))
        return "i386";
    return std::string(target_arch);
}

/// @brief Writes the 60-byte `ar` header of one member.
///
/// @param ar_out Output stream for the `ar` archive.
/// @param member_name Member filename (at most 15 characters).
/// @param size Member size in bytes (fewer than 11 digits).
/// @throws std::runtime_error If the name or size does not fit the header, or writing fails.
void write_ar_header(std::ofstream &ar_out, const std::string &member_name, std::uintmax_t size)
{
    if (member_name.size() > 15)
        throw std::runtime_error("ar member name too long: " + member_name);
    if (size > 9'999'999'999U)
        throw std::runtime_error("ar member too large for its header: " + member_name);
    std::ostringstream hdr;
    hdr << std::left << std::setw(16) << member_name << std::setw(12) << 0 << std::setw(6) << 0
        << std::setw(6) << 0 << std::setw(8) << std::oct << 0100644 << std::dec << std::setw(10)
        << size << "`\n";
    const std::string header_str = hdr.str();
    ar_out.write(header_str.data(), static_cast<std::streamsize>(header_str.size()));
    if (!ar_out || header_str.size() != 60)
        throw std::runtime_error("Failed writing ar member: " + member_name);
}

/// @brief Writes an in-memory member into an open Unix `ar` archive stream.
///
/// @param ar_out Output stream for the `ar` archive.
/// @param member_name Member filename (at most 15 characters).
/// @param data Raw member bytes.
/// @throws std::runtime_error If writing fails.
void write_ar_member(std::ofstream &ar_out, const std::string &member_name, const std::string &data)
{
    write_ar_header(ar_out, member_name, data.size());
    ar_out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if ((data.size() % 2) != 0)
        ar_out.put('\n');
    if (!ar_out)
        throw std::runtime_error("Failed writing ar member: " + member_name);
}

/// @brief Streams a file into an open Unix `ar` archive as one member.
///
/// @param ar_out Output stream for the `ar` archive.
/// @param member_name Member filename (at most 15 characters).
/// @param source File to copy; never read into memory as a whole.
/// @throws std::runtime_error If reading or writing fails.
void write_ar_file_member(std::ofstream &ar_out, const std::string &member_name,
                          const std::filesystem::path &source)
{
    const std::uintmax_t size = std::filesystem::file_size(source);
    write_ar_header(ar_out, member_name, size);
    std::uintmax_t copied = 0;
    read_file_chunks(source,
                     [&](const char *data, std::size_t count)
                     {
                         ar_out.write(data, static_cast<std::streamsize>(count));
                         copied += count;
                     });
    if (copied != size)
        throw std::runtime_error(source.string() + " changed while it was packaged");
    if ((size % 2) != 0)
        ar_out.put('\n');
    if (!ar_out)
        throw std::runtime_error("Failed writing ar member: " + member_name);
}

/// @brief Parses an unsigned decimal account ID without accepting trailing text.
///
/// @param text Candidate decimal text.
/// @param value Destination for the parsed identifier.
/// @return True when the whole text was a valid unsigned decimal number.
/// @throws None.
bool parse_decimal_id(std::string_view text, std::uint64_t &value)
{
    if (text.empty())
        return false;
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        return false;
    value = parsed;
    return true;
}

/// @brief Loads passwd or group account names keyed by their numeric IDs.
///
/// @param account_file Rootfs account database.
/// @param id_field Zero-based colon-delimited field containing the numeric ID.
/// @param names Destination map of numeric IDs to account names.
/// @throws std::runtime_error If an existing database cannot be read.
void load_account_names(const std::filesystem::path &account_file, std::size_t id_field,
                        std::map<std::uint64_t, std::string> &names)
{
    std::error_code exists_error;
    if (!std::filesystem::exists(account_file, exists_error))
    {
        if (exists_error)
            throw std::runtime_error("Unable to inspect account database " + account_file.string() +
                                     ": " + exists_error.message());
        return;
    }

    std::ifstream input(account_file);
    if (!input)
        throw std::runtime_error("Unable to read account database " + account_file.string());
    std::string line;
    while (std::getline(input, line))
    {
        std::vector<std::string_view> fields;
        std::string_view remaining(line);
        while (true)
        {
            const std::size_t separator = remaining.find(':');
            fields.push_back(remaining.substr(0, separator));
            if (separator == std::string_view::npos)
                break;
            remaining.remove_prefix(separator + 1);
        }
        if (fields.size() <= id_field || fields.empty())
            continue;
        std::uint64_t id = 0;
        if (parse_decimal_id(fields[id_field], id))
            names.insert_or_assign(id, std::string(fields.front()));
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading account database " + account_file.string());
}

/// @brief Computes the lowercase hex MD5 digest of a file.
///
/// @param file_path Regular file (read even without owner-read permission).
/// @return Lowercase hex MD5 string.
/// @throws std::runtime_error If reading or hashing fails.
std::string compute_file_md5(const std::filesystem::path &file_path)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                    EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_md5(), nullptr) != 1)
        throw std::runtime_error("Failed to initialize MD5");
    read_file_chunks(file_path,
                     [&](const char *data, std::size_t size)
                     {
                         if (EVP_DigestUpdate(context.get(), data, size) != 1)
                             throw std::runtime_error("Failed to update MD5");
                     });
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_length = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_length) != 1)
        throw std::runtime_error("Failed to finalize MD5");
    std::ostringstream hex;
    hex << std::hex << std::setfill('0');
    for (unsigned int index = 0; index < digest_length; ++index)
        hex << std::setw(2) << static_cast<unsigned int>(digest[index]);
    return hex.str();
}
} // namespace

PackageFormat parse_package_format(std::string_view value)
{
    if (value == "none")
        return PackageFormat::None;
    if (value == "tar.zst")
        return PackageFormat::TarZst;
    if (value == "deb")
        return PackageFormat::Deb;
    if (value == "pacman")
        return PackageFormat::Pacman;
    throw std::runtime_error("Invalid package_format '" + std::string(value) +
                             "': expected none, tar.zst, deb, or pacman");
}

std::string to_string(PackageFormat format)
{
    switch (format)
    {
    case PackageFormat::None:
        return "none";
    case PackageFormat::TarZst:
        return "tar.zst";
    case PackageFormat::Deb:
        return "deb";
    case PackageFormat::Pacman:
        return "pacman";
    }
    return "none";
}

/// @brief Loads rootfs account names for POSIX tar uname and gname fields.
///
/// @param rootfs Target root filesystem.
/// @return User and group names indexed by numeric ID.
/// @throws std::runtime_error If account files exist but cannot be read.
ArchiveAccountNames load_archive_account_names(const std::filesystem::path &rootfs)
{
    ArchiveAccountNames names;
    load_account_names(rootfs / "etc" / "passwd", 2, names.users);
    load_account_names(rootfs / "etc" / "group", 2, names.groups);
    return names;
}

std::filesystem::path export_binary_package(const core::PackageNode &node,
                                            const PackageManifest &manifest,
                                            const std::filesystem::path &rootfs,
                                            const PackageExportOptions &options)
{
    if (options.format == PackageFormat::None)
        throw std::runtime_error("Cannot export binary package with format 'none'");
    if (manifest.files.empty())
        throw std::runtime_error("Cannot export binary package for empty manifest: " +
                                 node.node_id);

    namespace fs = std::filesystem;
    const std::string pkg_name = sanitize_pkg_name(node.node_id);
    const std::string version = sanitize_version(infer_package_version(node));
    const std::string arch = sanitize_arch(options.target_arch);
    const std::string description = single_line(node.name.empty() ? pkg_name : node.name);
    const fs::path norm_rootfs = rootfs.lexically_normal();
    const ArchiveAccountNames account_names = load_archive_account_names(norm_rootfs);
    const auto owner_of = [&](std::uint64_t uid, std::uint64_t gid)
    {
        ArchiveEntryOwner owner;
        owner.uid = uid;
        owner.gid = gid;
        if (const auto user = account_names.users.find(uid); user != account_names.users.end())
            owner.uname = user->second;
        if (const auto group = account_names.groups.find(gid); group != account_names.groups.end())
            owner.gname = group->second;
        return owner;
    };

    // Archive members straight from the rootfs: owners and modes come from
    // the manifest, everything else (times, links, xattrs) from disk.
    struct Member
    {
        const TrackedFile *entry = nullptr;
        fs::path source;
        std::string rel;
    };
    std::vector<Member> members;
    std::uint64_t total_size_bytes = 0;
    for (const TrackedFile &entry : manifest.files)
    {
        if (entry.path.empty() || entry.path == "/")
            continue;
        if (entry.path == "/sources" || entry.path.starts_with("/sources/") ||
            entry.path == "/tmp" || entry.path.starts_with("/tmp/"))
            continue;
        if (entry.type != "dir" && entry.type != "file" && entry.type != "symlink")
            continue;
        if (!is_contained_manifest_path(entry.path))
            throw std::runtime_error("Manifest path leaves the rootfs: " + entry.path);
        const std::string rel = entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
        const fs::path source = norm_rootfs / rel;
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(source, ec)))
            continue;
        if (entry.type == "file")
            total_size_bytes += entry.size;
        members.push_back({&entry, source, rel});
    }
    if (members.empty())
        throw std::runtime_error("No exportable files found in rootfs for " + node.node_id);

    const auto write_members = [&](TarWriter &writer)
    {
        for (const Member &member : members)
            writer.add_path(member.source, "./" + member.rel,
                            owner_of(member.entry->uid, member.entry->gid), member.entry->mode);
    };

    fs::create_directories(options.output_dir);
    if (options.format == PackageFormat::TarZst)
    {
        const fs::path out_file =
            options.output_dir / (pkg_name + "-" + version + "-" + arch + ".tar.zst");
        TarWriter writer(out_file, ArchiveCompression::Zstd);
        write_members(writer);
        writer.close();
        return out_file;
    }

    if (options.format == PackageFormat::Deb)
    {
        const StagingDirectory staging(options.output_dir);
        const std::string deb_arch = map_deb_arch(arch);
        const std::uint64_t installed_kib = (total_size_bytes + 1023U) / 1024U;
        std::ostringstream control;
        control << "Package: " << pkg_name << '\n'
                << "Version: " << version << '\n'
                << "Section: misc\n"
                << "Priority: optional\n"
                << "Architecture: " << deb_arch << '\n'
                << "Maintainer: alfs-next <builder@localhost>\n"
                << "Installed-Size: " << installed_kib << '\n'
                << "Description: " << description << '\n';
        std::ostringstream md5sums;
        for (const Member &member : members)
        {
            if (member.entry->type == "file")
                md5sums << compute_file_md5(member.source) << "  " << member.rel << '\n';
        }

        const fs::path control_zst = staging.path / "control.tar.zst";
        {
            TarWriter writer(control_zst, ArchiveCompression::Zstd);
            writer.add_data("./control", control.str());
            writer.add_data("./md5sums", md5sums.str());
            writer.close();
        }
        const fs::path data_zst = staging.path / "data.tar.zst";
        {
            TarWriter writer(data_zst, ArchiveCompression::Zstd);
            write_members(writer);
            writer.close();
        }

        const fs::path out_file =
            options.output_dir / (pkg_name + "_" + version + "_" + deb_arch + ".deb");
        // Assembled in the staging directory and renamed into place: a failed
        // export never leaves a truncated .deb, and the payload is streamed.
        const fs::path partial = staging.path / "package.deb";
        {
            std::ofstream ar_out(partial, std::ios::binary | std::ios::trunc);
            if (!ar_out)
                throw std::runtime_error("Failed to open .deb output: " + partial.string());
            ar_out << "!<arch>\n";
            write_ar_member(ar_out, "debian-binary", "2.0\n");
            write_ar_file_member(ar_out, "control.tar.zst", control_zst);
            write_ar_file_member(ar_out, "data.tar.zst", data_zst);
            ar_out.close();
            if (!ar_out)
                throw std::runtime_error("Failed writing .deb output: " + out_file.string());
        }
        fs::rename(partial, out_file);
        return out_file;
    }

    // PackageFormat::Pacman: .PKGINFO first, then the payload, zstd-compressed.
    const auto build_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    std::ostringstream pkginfo;
    pkginfo << "pkgname = " << pkg_name << '\n'
            << "pkgver = " << version << "-1\n"
            << "pkgdesc = " << description << '\n'
            << "url = https://linuxfromscratch.org\n"
            << "builddate = " << build_epoch << '\n'
            << "packager = alfs-next <builder@localhost>\n"
            << "size = " << total_size_bytes << '\n'
            << "arch = " << arch << '\n';
    const fs::path out_file =
        options.output_dir / (pkg_name + "-" + version + "-1-" + arch + ".pkg.tar.zst");
    TarWriter writer(out_file, ArchiveCompression::Zstd);
    writer.add_data(".PKGINFO", pkginfo.str());
    write_members(writer);
    writer.close();
    return out_file;
}
} // namespace alfs::runner
