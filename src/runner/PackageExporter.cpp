#include "alfs/runner/PackageExporter.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <cerrno>
#include <sys/wait.h>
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
                const auto stamp =
                    std::chrono::steady_clock::now().time_since_epoch().count();
                path = parent /
                       (".alfs-pkg-" + std::to_string(static_cast<long long>(getpid())) +
                        "-" + std::to_string(stamp));
                std::filesystem::create_directories(path);
            }

            ~StagingDirectory()
            {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
            }
        };

        /// @brief Executes an external command with `execvp` without a shell.
        ///
        /// @param args Command and arguments.
        /// @return Process exit code.
        /// @throws std::runtime_error If fork or waitpid fails.
        int run_external(const std::vector<std::string> &args)
        {
            const pid_t pid = fork();
            if (pid < 0)
                throw std::runtime_error("fork() failed while running packager");
            if (pid == 0)
            {
                std::vector<char *> argv;
                argv.reserve(args.size() + 1);
                std::vector<std::string> mutable_args = args;
                for (std::string &arg : mutable_args)
                    argv.push_back(arg.data());
                argv.push_back(nullptr);
                execvp(argv[0], argv.data());
                _exit(127);
            }
            int status = 0;
            if (waitpid(pid, &status, 0) < 0)
                throw std::runtime_error("waitpid() failed while running packager");
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }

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
                const unsigned char lower =
                    static_cast<unsigned char>(std::tolower(ch));
                if (std::isalnum(lower) || lower == '+' || lower == '.' ||
                    lower == '-')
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

            static const std::regex ver_regex(
                R"(-([0-9]+(?:\.[0-9]+)*(?:[a-zA-Z0-9+.~-]*)?))");
            std::smatch match;
            if (std::regex_search(node.name, match, ver_regex) && match.size() > 1)
                return match[1].str();

            for (const auto &archive : node.artifacts)
            {
                if (archive.is_patch ||
                    archive.filename.find(".patch") != std::string::npos)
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
            return std::string(target_arch);
        }

        /// @brief Computes lowercase hex MD5 digest of a regular file.
        ///
        /// @param file_path Path to the file.
        /// @return Lowercase hex MD5 string.
        /// @throws std::runtime_error If opening or hashing fails.
        std::string compute_file_md5(const std::filesystem::path &file_path)
        {
            std::ifstream stream(file_path, std::ios::binary);
            if (!stream)
                throw std::runtime_error(
                    "Failed to open file for MD5: " + file_path.string());

            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            if (!ctx)
                throw std::runtime_error("Failed to allocate EVP_MD_CTX");
            if (EVP_DigestInit_ex(ctx, EVP_md5(), nullptr) != 1)
            {
                EVP_MD_CTX_free(ctx);
                throw std::runtime_error("Failed to initialize EVP_md5");
            }
            std::vector<char> buffer(65536);
            while (stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
                   stream.gcount() > 0)
            {
                if (EVP_DigestUpdate(
                        ctx, buffer.data(),
                        static_cast<std::size_t>(stream.gcount())) != 1)
                {
                    EVP_MD_CTX_free(ctx);
                    throw std::runtime_error("Failed to update EVP_md5");
                }
            }
            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned int digest_len = 0;
            if (EVP_DigestFinal_ex(ctx, digest, &digest_len) != 1)
            {
                EVP_MD_CTX_free(ctx);
                throw std::runtime_error("Failed to finalize EVP_md5");
            }
            EVP_MD_CTX_free(ctx);

            std::ostringstream hex;
            hex << std::hex << std::setfill('0');
            for (unsigned int i = 0; i < digest_len; ++i)
                hex << std::setw(2) << static_cast<unsigned int>(digest[i]);
            return hex.str();
        }

        /// @brief Decodes a POSIX octal or positive base-256 tar number.
        ///
        /// @param field Numeric field bytes.
        /// @param width Number of bytes in the field.
        /// @return Decoded unsigned value.
        /// @throws std::runtime_error If the field is malformed or overflows.
        std::uint64_t parse_tar_octal(const char *field, std::size_t width)
        {
            if (width == 0)
                throw std::runtime_error("Invalid zero-width tar number.");
            if ((static_cast<unsigned char>(field[0]) & 0x80U) != 0)
            {
                std::uint64_t value =
                    static_cast<unsigned char>(field[0]) & 0x7fU;
                for (std::size_t index = 1; index < width; ++index)
                {
                    if (value >
                        (std::numeric_limits<std::uint64_t>::max() >> 8U))
                        throw std::runtime_error("Tar numeric field overflows.");
                    value = (value << 8U) |
                            static_cast<unsigned char>(field[index]);
                }
                return value;
            }

            std::uint64_t value = 0;
            bool found_digit = false;
            for (std::size_t index = 0; index < width; ++index)
            {
                const unsigned char character =
                    static_cast<unsigned char>(field[index]);
                if (character == '\0' || character == ' ')
                {
                    if (found_digit)
                        break;
                    continue;
                }
                if (character < '0' || character > '7')
                    throw std::runtime_error("Malformed octal tar number.");
                found_digit = true;
                if (value >
                    (std::numeric_limits<std::uint64_t>::max() -
                     static_cast<std::uint64_t>(character - '0')) /
                        8U)
                    throw std::runtime_error("Tar numeric field overflows.");
                value = value * 8U + static_cast<std::uint64_t>(character - '0');
            }
            return value;
        }

        /// @brief Writes an unsigned value as a POSIX tar numeric field.
        ///
        /// @param field Destination field.
        /// @param width Number of bytes in the field.
        /// @param value Unsigned value to encode.
        /// @throws std::runtime_error If the value cannot fit the tar field.
        void write_tar_octal(char *field, std::size_t width, std::uint64_t value)
        {
            if (width < 2)
                throw std::runtime_error("Invalid tar numeric field width.");
            const unsigned int octal_bits =
                static_cast<unsigned int>((width - 1) * 3);
            const std::uint64_t max_octal =
                octal_bits >= 64
                    ? std::numeric_limits<std::uint64_t>::max()
                    : (std::uint64_t{1} << octal_bits) - 1;
            std::fill(field, field + width, '\0');
            if (value <= max_octal)
            {
                std::size_t position = width - 1;
                while (position > 0)
                {
                    field[--position] =
                        static_cast<char>('0' + (value & std::uint64_t{7}));
                    value >>= 3U;
                }
                return;
            }

            std::fill(field, field + width, '\0');
            for (std::size_t position = width; position > 1; --position)
            {
                field[position - 1] = static_cast<char>(value & 0xffU);
                value >>= 8U;
            }
            if (value > 0x7fU)
                throw std::runtime_error("Ownership value exceeds tar field capacity.");
            field[0] = static_cast<char>(0x80U | value);
        }

        /// @brief Size of one POSIX tar header block in bytes.
        constexpr std::size_t kTarBlockSize = 512;

        /// @brief Decodes a NUL-terminated tar header string.
        ///
        /// @param field String field in a tar header.
        /// @param width Field capacity.
        /// @return Decoded field contents.
        /// @throws None.
        std::string tar_header_string(const char *field, std::size_t width)
        {
            std::size_t length = 0;
            while (length < width && field[length] != '\0')
                ++length;
            while (length > 0 && field[length - 1] == ' ')
                --length;
            return std::string(field, length);
        }

        /// @brief Combines the name and prefix fields of a POSIX tar header.
        ///
        /// @param header Tar header block.
        /// @return Relative member name represented by the header.
        /// @throws None.
        std::string tar_header_path(const std::array<char, kTarBlockSize> &header)
        {
            const std::string name = tar_header_string(header.data(), 100);
            const std::string prefix = tar_header_string(header.data() + 345, 155);
            if (prefix.empty())
                return name;
            return prefix + "/" + name;
        }

        /// @brief Converts a tar member name or chroot path to an absolute rootfs key.
        ///
        /// @param path Archive member path or in-chroot path.
        /// @return Normalized absolute rootfs path, or empty for an unsafe traversal.
        /// @throws None.
        std::string normalize_archive_path(std::string_view path)
        {
            if (path.empty())
                return {};
            std::filesystem::path normalized(path);
            if (normalized.is_absolute())
                normalized = normalized.relative_path();
            normalized = normalized.lexically_normal();
            if (normalized == ".")
                return "/";
            for (const std::filesystem::path &component : normalized)
            {
                if (component == "..")
                    return {};
            }
            std::string normalized_string = normalized.generic_string();
            while (!normalized_string.empty() &&
                   normalized_string.back() == '/')
                normalized_string.pop_back();
            if (normalized_string.empty() || normalized_string == ".")
                return "/";
            return "/" + normalized_string;
        }

        /// @brief Writes a single member into an open Unix `ar` archive stream.
        ///
        /// @param ar_out Output stream for the `ar` archive.
        /// @param member_name Member filename (<= 15 chars).
        /// @param data Raw member bytes.
        /// @throws std::runtime_error If writing fails.
        void write_ar_member(
            std::ofstream &ar_out,
            const std::string &member_name,
            const std::string &data)
        {
            std::ostringstream hdr;
            hdr << std::left << std::setw(16) << member_name
                << std::setw(12) << 0
                << std::setw(6) << 0
                << std::setw(6) << 0
                << std::setw(8) << std::oct << 0100644 << std::dec
                << std::setw(10) << data.size()
                << "`\n";
            const std::string header_str = hdr.str();
            ar_out.write(header_str.data(), 60);
            ar_out.write(data.data(), static_cast<std::streamsize>(data.size()));
            if ((data.size() % 2) != 0)
                ar_out.put('\n');
            if (!ar_out)
                throw std::runtime_error(
                    "Failed writing ar member: " + member_name);
        }

        /// @brief Reads an entire file into a std::string.
        ///
        /// @param path File path to read.
        /// @return File contents.
        /// @throws std::runtime_error If opening or reading fails.
        std::string read_binary_file(const std::filesystem::path &path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                throw std::runtime_error("Failed to open file: " + path.string());
            std::ostringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }
        /// @brief Preserves an extended tar header until its member path is known.
        struct PendingTarExtension
        {
            std::vector<char> bytes;
        };

        /// @brief Reads one fixed-size tar block.
        ///
        /// @param input Input tar stream.
        /// @param block Destination block.
        /// @return True when a complete block was read, false at clean EOF.
        /// @throws std::runtime_error If the archive ends in a partial block.
        bool read_tar_block(
            std::istream &input,
            std::array<char, kTarBlockSize> &block)
        {
            input.read(block.data(), static_cast<std::streamsize>(block.size()));
            if (input.gcount() == 0 && input.eof())
                return false;
            if (input.gcount() != static_cast<std::streamsize>(block.size()))
                throw std::runtime_error("Truncated tar archive header.");
            return true;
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
            const auto result = std::from_chars(
                text.data(), text.data() + text.size(), parsed);
            if (result.ec != std::errc{} ||
                result.ptr != text.data() + text.size())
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
        void load_account_names(
            const std::filesystem::path &account_file,
            std::size_t id_field,
            std::map<std::uint64_t, std::string> &names)
        {
            std::error_code exists_error;
            if (!std::filesystem::exists(account_file, exists_error))
            {
                if (exists_error)
                    throw std::runtime_error(
                        "Unable to inspect account database " +
                        account_file.string() + ": " +
                        exists_error.message());
                return;
            }

            std::ifstream input(account_file);
            if (!input)
                throw std::runtime_error(
                    "Unable to read account database " +
                    account_file.string());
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
                throw std::runtime_error(
                    "Failed while reading account database " +
                    account_file.string());
        }

        /// @brief Reads a tar member payload and its block padding for a pending extension.
        ///
        /// @param input Input tar stream positioned after the extension header.
        /// @param header Extension header block.
        /// @param size Extension payload byte count.
        /// @return Complete raw extension, including header and padded body.
        /// @throws std::runtime_error If the payload is truncated or too large.
        std::vector<char> read_tar_extension(
            std::istream &input,
            const std::array<char, kTarBlockSize> &header,
            std::uint64_t size)
        {
            if (size > std::numeric_limits<std::size_t>::max() -
                           (kTarBlockSize * 2))
                throw std::runtime_error("Tar extension is too large to process.");
            const std::uint64_t padded_size =
                ((size + kTarBlockSize - 1) / kTarBlockSize) * kTarBlockSize;
            if (padded_size > std::numeric_limits<std::size_t>::max() -
                                  kTarBlockSize ||
                padded_size > static_cast<std::uint64_t>(
                                  std::numeric_limits<std::streamsize>::max()))
                throw std::runtime_error("Tar extension exceeds stream capacity.");
            std::vector<char> bytes(
                kTarBlockSize + static_cast<std::size_t>(padded_size));
            std::copy(header.begin(), header.end(), bytes.begin());
            if (padded_size != 0)
            {
                input.read(
                    bytes.data() + kTarBlockSize,
                    static_cast<std::streamsize>(padded_size));
                if (input.gcount() != static_cast<std::streamsize>(padded_size))
                    throw std::runtime_error("Truncated tar extension payload.");
            }
            return bytes;
        }

        /// @brief Extracts the path override from a POSIX extended header.
        ///
        /// @param extension Raw extended header bytes.
        /// @param payload_size Exact unpadded PAX payload length.
        /// @return Last valid path attribute, or an empty string when absent.
        /// @throws std::runtime_error If a PAX record length is malformed.
        std::string pax_path_override(
            const std::vector<char> &extension,
            std::uint64_t payload_size)
        {
            const std::string_view payload(
                extension.data() + kTarBlockSize,
                static_cast<std::size_t>(payload_size));
            std::string path;
            std::size_t position = 0;
            while (position < payload.size())
            {
                const std::size_t space = payload.find(' ', position);
                if (space == std::string_view::npos)
                    throw std::runtime_error("Malformed PAX record length.");
                std::size_t record_size = 0;
                const auto parsed = std::from_chars(
                    payload.data() + position,
                    payload.data() + space,
                    record_size);
                if (parsed.ec != std::errc{} ||
                    parsed.ptr != payload.data() + space ||
                    record_size == 0 ||
                    record_size > payload.size() - position)
                    throw std::runtime_error("Invalid PAX record length.");
                const std::size_t body_start = space + 1;
                const std::size_t record_end = position + record_size;
                const std::size_t equals =
                    payload.find('=', body_start);
                if (equals == std::string_view::npos || equals >= record_end)
                    throw std::runtime_error("Malformed PAX key/value record.");
                if (payload.substr(body_start, equals - body_start) == "path")
                {
                    std::size_t value_end = record_end;
                    if (value_end > equals + 1 &&
                        payload[value_end - 1] == '\n')
                        --value_end;
                    path.assign(
                        payload.substr(equals + 1, value_end - equals - 1));
                }
                position = record_end;
            }
            return path;
        }

        /// @brief Adds a correctly sized POSIX extended-header record.
        ///
        /// @param key PAX attribute key.
        /// @param value Attribute value.
        /// @param payload Output payload receiving the record.
        /// @throws None.
        void append_pax_record(
            std::string_view key,
            std::string_view value,
            std::string &payload)
        {
            const std::string body =
                std::string(key) + "=" + std::string(value) + "\n";
            std::size_t record_size = body.size() + 2;
            while (true)
            {
                const std::size_t updated_size =
                    body.size() + std::to_string(record_size).size() + 1;
                if (updated_size == record_size)
                    break;
                record_size = updated_size;
            }
            payload += std::to_string(record_size) + " " + body;
        }

        /// @brief Recomputes a tar header checksum after field modification.
        ///
        /// @param header Header to update in place.
        /// @throws None.
        void update_tar_header_checksum(
            std::array<char, kTarBlockSize> &header)
        {
            std::fill(header.begin() + 148, header.begin() + 156, ' ');
            unsigned long checksum = 0;
            for (const unsigned char byte : header)
                checksum += byte;
            std::snprintf(
                header.data() + 148, 7, "%06lo", checksum);
            header[154] = '\0';
            header[155] = ' ';
        }

        /// @brief Creates a PAX extension that overrides numeric and account ownership.
        ///
        /// @param ownership Numeric UID/GID to set for the following member.
        /// @param account_names Rootfs account names used when available.
        /// @return Complete padded PAX header and payload.
        /// @throws std::runtime_error If the ownership values exceed tar field limits.
        std::vector<char> make_ownership_pax_extension(
            const ArchiveOwnership &ownership,
            const ArchiveAccountNames &account_names)
        {
            std::string payload;
            append_pax_record("uid", std::to_string(ownership.uid), payload);
            append_pax_record("gid", std::to_string(ownership.gid), payload);
            const auto user = account_names.users.find(ownership.uid);
            if (user != account_names.users.end())
                append_pax_record("uname", user->second, payload);
            const auto group = account_names.groups.find(ownership.gid);
            if (group != account_names.groups.end())
                append_pax_record("gname", group->second, payload);

            const std::uint64_t padded_size =
                ((payload.size() + kTarBlockSize - 1) / kTarBlockSize) *
                kTarBlockSize;
            std::vector<char> bytes(
                kTarBlockSize + static_cast<std::size_t>(padded_size), '\0');
            std::array<char, kTarBlockSize> header{};
            const std::string name = "PaxHeaders/ALFS-ownership";
            std::copy(name.begin(), name.end(), header.begin());
            write_tar_octal(header.data() + 100, 8, 0644);
            write_tar_octal(header.data() + 108, 8, 0);
            write_tar_octal(header.data() + 116, 8, 0);
            write_tar_octal(header.data() + 124, 12, payload.size());
            write_tar_octal(header.data() + 136, 12, 0);
            header[156] = 'x';
            std::memcpy(header.data() + 257, "ustar", 5);
            header[262] = '\0';
            std::memcpy(header.data() + 263, "00", 2);
            update_tar_header_checksum(header);
            std::copy(header.begin(), header.end(), bytes.begin());
            std::copy(
                payload.begin(), payload.end(), bytes.begin() + kTarBlockSize);
            return bytes;
        }

        /// @brief Writes a complete buffer and reports archive output failures.
        ///
        /// @param output Destination tar stream.
        /// @param data Bytes to write.
        /// @param size Number of bytes to write.
        /// @throws std::runtime_error If the destination stream fails.
        void write_tar_bytes(
            std::ostream &output,
            const char *data,
            std::size_t size)
        {
            output.write(data, static_cast<std::streamsize>(size));
            if (!output)
                throw std::runtime_error("Failed while writing rewritten tar archive.");
        }

        /// @brief Copies a tar member body and block padding without buffering the file.
        ///
        /// @param input Input tar stream.
        /// @param output Rewritten tar stream.
        /// @param size Exact member payload size.
        /// @throws std::runtime_error If the body is truncated or the output fails.
        void copy_tar_member_body(
            std::istream &input,
            std::ostream &output,
            std::uint64_t size)
        {
            if (size > std::numeric_limits<std::uint64_t>::max() -
                           (kTarBlockSize - 1))
                throw std::runtime_error("Tar member size overflows.");
            const std::uint64_t padded_size =
                ((size + kTarBlockSize - 1) / kTarBlockSize) *
                kTarBlockSize;
            std::array<char, 64 * 1024> buffer{};
            std::uint64_t remaining = padded_size;
            while (remaining > 0)
            {
                const std::size_t chunk = static_cast<std::size_t>(
                    std::min<std::uint64_t>(remaining, buffer.size()));
                input.read(
                    buffer.data(), static_cast<std::streamsize>(chunk));
                if (input.gcount() != static_cast<std::streamsize>(chunk))
                    throw std::runtime_error("Truncated tar member payload.");
                write_tar_bytes(output, buffer.data(), chunk);
                remaining -= chunk;
            }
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
        throw std::runtime_error(
            "Invalid package_format '" + std::string(value) +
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
    ArchiveAccountNames load_archive_account_names(
        const std::filesystem::path &rootfs)
    {
        ArchiveAccountNames names;
        load_account_names(rootfs / "etc" / "passwd", 2, names.users);
        load_account_names(rootfs / "etc" / "group", 2, names.groups);
        return names;
    }

    /// @brief Rewrites member ownership while preserving tar data and other metadata.
    ///
    /// @param input_path Uncompressed input archive from GNU tar.
    /// @param output_path Uncompressed archive receiving rewritten headers.
    /// @param ownership Per-path ownership map filtered to existing rootfs entries.
    /// @param account_names Account names from rootfs passwd and group databases.
    /// @throws std::runtime_error If the archive is malformed or cannot be rewritten.
    void rewrite_tar_ownership(
        const std::filesystem::path &input_path,
        const std::filesystem::path &output_path,
        const std::map<std::string, ArchiveOwnership> &ownership,
        const ArchiveAccountNames &account_names)
    {
        std::ifstream input(input_path, std::ios::binary);
        std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
        if (!input || !output)
            throw std::runtime_error(
                "Unable to open temporary tar files for ownership rewriting.");

        std::vector<PendingTarExtension> pending_extensions;
        std::string pax_path;
        std::string long_name;
        std::array<char, kTarBlockSize> header{};
        while (read_tar_block(input, header))
        {
            const std::uint64_t size =
                parse_tar_octal(header.data() + 124, 12);
            const char type = header[156];
            if (type == 'g')
            {
                write_tar_bytes(output, header.data(), header.size());
                copy_tar_member_body(input, output, size);
                continue;
            }
            if (type == 'x' || type == 'L' || type == 'K')
            {
                std::vector<char> extension =
                    read_tar_extension(input, header, size);
                PendingTarExtension pending;
                pending.bytes = std::move(extension);
                if (type == 'x')
                {
                    const std::string path_override =
                        pax_path_override(pending.bytes, size);
                    if (!path_override.empty())
                        pax_path = path_override;
                }
                else if (type == 'L')
                {
                    const std::size_t payload_size =
                        static_cast<std::size_t>(size);
                    std::string name(
                        pending.bytes.data() + kTarBlockSize,
                        payload_size);
                    while (!name.empty() &&
                           (name.back() == '\0' || name.back() == '\n'))
                        name.pop_back();
                    long_name = std::move(name);
                }
                pending_extensions.push_back(std::move(pending));
                continue;
            }

            const std::string member_path =
                !pax_path.empty()
                    ? pax_path
                    : (!long_name.empty()
                           ? long_name
                           : tar_header_path(header));
            const std::string normalized_path =
                normalize_archive_path(member_path);
            const auto entry = ownership.find(normalized_path);
            for (const PendingTarExtension &pending : pending_extensions)
                write_tar_bytes(
                    output, pending.bytes.data(), pending.bytes.size());
            if (entry != ownership.end())
            {
                write_tar_octal(header.data() + 108, 8, entry->second.uid);
                write_tar_octal(header.data() + 116, 8, entry->second.gid);
                const auto user = account_names.users.find(entry->second.uid);
                if (user != account_names.users.end())
                {
                    std::fill(header.begin() + 265, header.begin() + 297, '\0');
                    std::copy_n(
                        user->second.begin(),
                        std::min(user->second.size(), std::size_t{32}),
                        header.begin() + 265);
                }
                const auto group = account_names.groups.find(entry->second.gid);
                if (group != account_names.groups.end())
                {
                    std::fill(header.begin() + 297, header.begin() + 329, '\0');
                    std::copy_n(
                        group->second.begin(),
                        std::min(group->second.size(), std::size_t{32}),
                        header.begin() + 297);
                }
                update_tar_header_checksum(header);
                const std::vector<char> pax_extension =
                    make_ownership_pax_extension(entry->second, account_names);
                write_tar_bytes(
                    output, pax_extension.data(), pax_extension.size());
            }
            write_tar_bytes(output, header.data(), header.size());
            copy_tar_member_body(input, output, size);
            pending_extensions.clear();
            pax_path.clear();
            long_name.clear();
        }
        if (!pending_extensions.empty())
        {
            for (const PendingTarExtension &pending : pending_extensions)
                write_tar_bytes(
                    output, pending.bytes.data(), pending.bytes.size());
        }
        output.close();
        if (!output)
            throw std::runtime_error(
                "Failed while finishing rewritten tar archive.");
    }

    namespace
    {
        /// @brief Rewrites staged archive member modes while preserving payloads and extensions.
        ///
        /// @param input_path Archive produced from readable staging files.
        /// @param output_path Destination archive with manifest modes encoded.
        /// @param modes Mapping from normalized archive paths to POSIX modes.
        /// @throws std::runtime_error If the archive cannot be read or rewritten.
        void rewrite_tar_modes(
            const std::filesystem::path &input_path,
            const std::filesystem::path &output_path,
            const std::map<std::string, std::uint32_t> &modes)
        {
            std::ifstream input(input_path, std::ios::binary);
            std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
            if (!input || !output)
                throw std::runtime_error("Unable to open temporary tar files for mode rewriting.");
            std::vector<PendingTarExtension> pending_extensions;
            std::string pax_path;
            std::string long_name;
            std::array<char, kTarBlockSize> header{};
            while (read_tar_block(input, header))
            {
                const std::uint64_t size = parse_tar_octal(header.data() + 124, 12);
                const char type = header[156];
                if (type == 'g')
                {
                    write_tar_bytes(output, header.data(), header.size());
                    copy_tar_member_body(input, output, size);
                    continue;
                }
                if (type == 'x' || type == 'L' || type == 'K')
                {
                    std::vector<char> extension = read_tar_extension(input, header, size);
                    PendingTarExtension pending;
                    pending.bytes = std::move(extension);
                    if (type == 'x')
                    {
                        const std::string override_path = pax_path_override(pending.bytes, size);
                        if (!override_path.empty())
                            pax_path = override_path;
                    }
                    else if (type == 'L')
                    {
                        std::string name(pending.bytes.data() + kTarBlockSize,
                                         static_cast<std::size_t>(size));
                        while (!name.empty() && (name.back() == '\0' || name.back() == '\n'))
                            name.pop_back();
                        long_name = std::move(name);
                    }
                    pending_extensions.push_back(std::move(pending));
                    continue;
                }
                const std::string member_path = !pax_path.empty()
                    ? pax_path
                    : (!long_name.empty() ? long_name : tar_header_path(header));
                const auto mode = modes.find(normalize_archive_path(member_path));
                for (const PendingTarExtension &pending : pending_extensions)
                    write_tar_bytes(output, pending.bytes.data(), pending.bytes.size());
                if (mode != modes.end())
                {
                    write_tar_octal(header.data() + 100, 8, mode->second);
                    update_tar_header_checksum(header);
                }
                write_tar_bytes(output, header.data(), header.size());
                copy_tar_member_body(input, output, size);
                pending_extensions.clear();
                pax_path.clear();
                long_name.clear();
            }
            for (const PendingTarExtension &pending : pending_extensions)
                write_tar_bytes(output, pending.bytes.data(), pending.bytes.size());
            output.close();
            if (!output)
                throw std::runtime_error("Failed while finishing tar mode rewriting.");
        }
    } // namespace

    std::filesystem::path export_binary_package(
        const core::PackageNode &node,
        const PackageManifest &manifest,
        const std::filesystem::path &rootfs,
        const PackageExportOptions &options)
    {
        if (options.format == PackageFormat::None)
            throw std::runtime_error("Cannot export binary package with format 'none'");
        if (manifest.files.empty())
            throw std::runtime_error(
                "Cannot export binary package for empty manifest: " + node.node_id);

        namespace fs = std::filesystem;
        const std::string pkg_name = sanitize_pkg_name(node.node_id);
        const std::string version = infer_package_version(node);
        const fs::path norm_rootfs = rootfs.lexically_normal();

        StagingDirectory staging(options.output_dir);
        const fs::path data_root = staging.path / "data";
        fs::create_directories(data_root);

        std::map<std::string, ArchiveOwnership> ownership;
        std::map<std::string, std::uint32_t> archive_modes;
        std::vector<std::string> staged_rel_paths;
        std::uint64_t total_size_bytes = 0;

        for (const TrackedFile &entry : manifest.files)
        {
            if (entry.path.empty() || entry.path == "/")
                continue;
            if (entry.path == "/sources" || entry.path.starts_with("/sources/") ||
                entry.path == "/tmp" || entry.path.starts_with("/tmp/"))
                continue;

            const std::string rel =
                entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
            const fs::path src = norm_rootfs / rel;
            const fs::path dst = data_root / rel;

            std::error_code ec;
            const fs::file_status st = fs::symlink_status(src, ec);
            if (ec || !fs::exists(st))
                continue;

            if (dst.has_parent_path())
                fs::create_directories(dst.parent_path());

            if (entry.type == "dir")
            {
                fs::create_directories(dst);
                const fs::perms staging_mode = static_cast<fs::perms>(entry.mode) |
                                               fs::perms::owner_all;
                fs::permissions(dst, staging_mode, fs::perm_options::replace, ec);
            }
            else if (entry.type == "symlink")
            {
                const fs::path target = fs::read_symlink(src);
                fs::create_symlink(target, dst);
            }
            else if (entry.type == "file")
            {
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
                if (ec)
                {
                    const int copy_error = ec.value();
                    if (copy_error != EACCES && copy_error != EPERM)
                        throw fs::filesystem_error("Unable to stage tracked package file", src, dst, ec);
                    ec.clear();
                    if (!copy_file_in_user_namespace(src, dst))
                    {
                        std::cerr << "[WARN] Unable to read tracked file for package export: "
                                  << entry.path << '\n';
                        continue;
                    }
                }
                const fs::perms readable_mode = static_cast<fs::perms>(entry.mode) |
                                                fs::perms::owner_read;
                fs::permissions(dst, readable_mode, fs::perm_options::replace, ec);
                if (ec)
                    throw fs::filesystem_error("Unable to set staged package file mode", dst, ec);
                total_size_bytes += entry.size;
            }
            else
            {
                continue;
            }

            const std::string normalized_path =
                normalize_archive_path(entry.path);
            if (normalized_path.empty())
                continue;
            ownership[normalized_path] =
                ArchiveOwnership{entry.uid, entry.gid};
            archive_modes[normalized_path] = entry.mode;
            staged_rel_paths.push_back("./" + rel);
        }

        if (staged_rel_paths.empty())
            throw std::runtime_error(
                "No exportable files found in rootfs for " + node.node_id);

        const fs::path list_file = staging.path / "files.lst";
        {
            std::ofstream out(list_file, std::ios::binary | std::ios::trunc);
            for (const std::string &rel_path : staged_rel_paths)
            {
                out.write(rel_path.data(),
                          static_cast<std::streamsize>(rel_path.size()));
                out.put('\0');
            }
        }

        const fs::path raw_tar = staging.path / "raw.tar";
        if (run_external({"tar",
                          "--format=posix",
                          "--numeric-owner",
                          "--owner=0",
                          "--group=0",
                          "--no-recursion",
                          "-C",
                          data_root.string(),
                          "--null",
                          "-T",
                          list_file.string(),
                          "-cf",
                          raw_tar.string()}) != 0)
        {
            throw std::runtime_error("tar failed while staging " + node.node_id);
        }

        const fs::path owned_tar = staging.path / "owned.tar";
        const ArchiveAccountNames account_names =
            load_archive_account_names(norm_rootfs);
        rewrite_tar_ownership(raw_tar, owned_tar, ownership, account_names);
        const fs::path final_tar = staging.path / "final.tar";
        rewrite_tar_modes(owned_tar, final_tar, archive_modes);
        std::map<std::string, std::string> staged_md5sums;
        for (const TrackedFile &entry : manifest.files)
        {
            if (entry.type != "file")
                continue;
            const std::string rel =
                entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
            const fs::path staged_path = data_root / rel;
            if (!fs::exists(staged_path))
                continue;
            if (options.format == PackageFormat::Deb)
                staged_md5sums[rel] = compute_file_md5(staged_path);
            std::error_code mode_error;
            fs::permissions(staged_path, static_cast<fs::perms>(entry.mode),
                            fs::perm_options::replace, mode_error);
            if (mode_error)
                throw fs::filesystem_error("Unable to apply tracked package mode", staged_path, mode_error);
        }
        for (auto entry = manifest.files.rbegin(); entry != manifest.files.rend(); ++entry)
        {
            if (entry->type != "dir")
                continue;
            const std::string rel = entry->path.front() == '/'
                ? entry->path.substr(1)
                : entry->path;
            const fs::path staged_path = data_root / rel;
            std::error_code mode_error;
            fs::permissions(staged_path, static_cast<fs::perms>(entry->mode),
                            fs::perm_options::replace, mode_error);
            if (mode_error)
                throw fs::filesystem_error("Unable to apply tracked package mode", staged_path, mode_error);
        }

        if (options.format == PackageFormat::TarZst)
        {
            const fs::path out_file =
                options.output_dir /
                (pkg_name + "-" + version + "-" + options.target_arch + ".tar.zst");
            if (run_external({"zstd", "-q", "-f", final_tar.string(), "-o",
                              out_file.string()}) != 0)
                throw std::runtime_error("zstd failed for " + out_file.string());
            return out_file;
        }

        if (options.format == PackageFormat::Deb)
        {
            const std::string deb_arch = map_deb_arch(options.target_arch);
            const fs::path control_dir = staging.path / "control";
            fs::create_directories(control_dir);

            const std::uint64_t installed_kib = (total_size_bytes + 1023U) / 1024U;
            {
                std::ofstream ctrl(control_dir / "control", std::ios::trunc);
                ctrl << "Package: " << pkg_name << '\n'
                     << "Version: " << version << '\n'
                     << "Section: misc\n"
                     << "Priority: optional\n"
                     << "Architecture: " << deb_arch << '\n'
                     << "Maintainer: alfs-next <builder@localhost>\n"
                     << "Installed-Size: " << installed_kib << '\n'
                     << "Description: "
                     << (node.name.empty() ? pkg_name : node.name) << '\n';
            }
            {
                std::ofstream md5s(control_dir / "md5sums", std::ios::trunc);
                for (const TrackedFile &entry : manifest.files)
                {
                    if (entry.type != "file")
                        continue;
                    const std::string rel =
                        entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
                    const auto digest = staged_md5sums.find(rel);
                    if (digest != staged_md5sums.end())
                        md5s << digest->second << "  " << rel << '\n';
                }
            }

            const fs::path control_tar = staging.path / "control.tar";
            if (run_external({"tar", "--format=posix", "--numeric-owner",
                              "--owner=0", "--group=0", "-C",
                              control_dir.string(), "-cf", control_tar.string(),
                              "./control", "./md5sums"}) != 0)
                throw std::runtime_error("tar failed creating control.tar");

            const fs::path control_zst = staging.path / "control.tar.zst";
            const fs::path data_zst = staging.path / "data.tar.zst";
            if (run_external({"zstd", "-q", "-f", control_tar.string(), "-o",
                              control_zst.string()}) != 0 ||
                run_external({"zstd", "-q", "-f", final_tar.string(), "-o",
                              data_zst.string()}) != 0)
                throw std::runtime_error("zstd failed creating .deb payloads");

            const fs::path out_file =
                options.output_dir /
                (pkg_name + "_" + version + "_" + deb_arch + ".deb");
            std::ofstream ar_out(out_file, std::ios::binary | std::ios::trunc);
            if (!ar_out)
                throw std::runtime_error(
                    "Failed to open .deb output: " + out_file.string());
            ar_out << "!<arch>\n";
            write_ar_member(ar_out, "debian-binary", "2.0\n");
            write_ar_member(ar_out, "control.tar.zst",
                            read_binary_file(control_zst));
            write_ar_member(ar_out, "data.tar.zst", read_binary_file(data_zst));
            ar_out.close();
            if (!ar_out)
                throw std::runtime_error(
                    "Failed writing .deb output: " + out_file.string());
            return out_file;
        }

        // PackageFormat::Pacman
        const fs::path pkginfo_dir = staging.path / "pkginfo";
        fs::create_directories(pkginfo_dir);
        const auto build_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
        {
            std::ofstream pkginfo(pkginfo_dir / ".PKGINFO", std::ios::trunc);
            pkginfo << "pkgname = " << pkg_name << '\n'
                    << "pkgver = " << version << "-1\n"
                    << "pkgdesc = "
                    << (node.name.empty() ? pkg_name : node.name) << '\n'
                    << "url = https://linuxfromscratch.org\n"
                    << "builddate = " << build_epoch << '\n'
                    << "packager = alfs-next <builder@localhost>\n"
                    << "size = " << total_size_bytes << '\n'
                    << "arch = " << options.target_arch << '\n';
        }
        const fs::path pacman_tar = staging.path / "pacman.tar";
        if (run_external({"tar", "--format=posix", "--numeric-owner",
                          "--owner=0", "--group=0", "-C",
                          pkginfo_dir.string(), "-cf", pacman_tar.string(),
                          ".PKGINFO"}) != 0 ||
            run_external({"tar", "--concatenate",
                          "--file=" + pacman_tar.string(),
                          final_tar.string()}) != 0)
            throw std::runtime_error("tar failed creating pacman archive");

        const fs::path out_file =
            options.output_dir /
            (pkg_name + "-" + version + "-1-" + options.target_arch + ".pkg.tar.zst");
        if (run_external({"zstd", "-q", "-f", pacman_tar.string(), "-o",
                          out_file.string()}) != 0)
            throw std::runtime_error("zstd failed for " + out_file.string());
        return out_file;
    }
} // namespace alfs::runner
