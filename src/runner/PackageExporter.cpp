#include "alfs/runner/PackageExporter.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <openssl/evp.h>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <vector>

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

        /// @brief Writes an octal integer into a fixed-width ustar header field.
        ///
        /// @param field Destination buffer.
        /// @param size Buffer size including NUL terminator.
        /// @param value Value to encode.
        /// @throws None.
        void write_tar_octal(char *field, std::size_t size, std::uint64_t value)
        {
            std::memset(field, '0', size - 1);
            field[size - 1] = '\0';
            for (std::size_t idx = size - 1; idx > 0; --idx)
            {
                field[idx - 1] = static_cast<char>('0' + (value & 7U));
                value >>= 3U;
            }
        }

        /// @brief Parses an octal integer from a ustar header field.
        ///
        /// @param field Source buffer.
        /// @param size Buffer size.
        /// @return Parsed unsigned integer.
        /// @throws None.
        std::uint64_t parse_tar_octal(const char *field, std::size_t size)
        {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < size; ++i)
            {
                const char ch = field[i];
                if (ch == '\0' || ch == ' ')
                    continue;
                if (ch >= '0' && ch <= '7')
                    value = (value << 3U) | static_cast<std::uint64_t>(ch - '0');
            }
            return value;
        }

        /// @brief Recomputes and writes the ustar header checksum.
        ///
        /// @param header 512-byte ustar header block.
        /// @throws None.
        void update_tar_checksum(std::array<char, 512> &header)
        {
            std::memset(header.data() + 148, ' ', 8);
            std::uint64_t sum = 0;
            for (const char ch : header)
                sum += static_cast<unsigned char>(ch);
            std::snprintf(header.data() + 148, 7, "%06llo",
                          static_cast<unsigned long long>(sum));
            header[154] = '\0';
            header[155] = ' ';
        }

        /// @brief Normalizes a tar entry path to a leading-slash in-chroot path.
        ///
        /// @param raw_name Raw tar header path.
        /// @return Normalized path starting with '/'.
        /// @throws None.
        std::string normalize_tar_path(std::string_view raw_name)
        {
            std::string s(raw_name);
            while (s.starts_with("./"))
                s.erase(0, 2);
            while (s.size() > 1 && s.back() == '/')
                s.pop_back();
            if (s.empty() || s == ".")
                return "/";
            if (s.front() != '/')
                s = "/" + s;
            return s;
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

    ArchiveAccountNames load_archive_account_names(
        const std::filesystem::path &rootfs)
    {
        ArchiveAccountNames names;
        auto parse_file = [](const std::filesystem::path &p,
                             std::map<std::uint64_t, std::string> &out)
        {
            std::ifstream in(p);
            if (!in)
                return;
            std::string line;
            while (std::getline(in, line))
            {
                if (line.empty() || line.front() == '#')
                    continue;
                const std::size_t c1 = line.find(':');
                if (c1 == std::string::npos)
                    continue;
                const std::size_t c2 = line.find(':', c1 + 1);
                if (c2 == std::string::npos)
                    continue;
                const std::size_t c3 = line.find(':', c2 + 1);
                if (c3 == std::string::npos)
                    continue;
                const std::string name = line.substr(0, c1);
                try
                {
                    const std::uint64_t id =
                        std::stoull(line.substr(c2 + 1, c3 - c2 - 1));
                    out.emplace(id, name);
                }
                catch (const std::exception &)
                {
                    continue;
                }
            }
        };
        parse_file(rootfs / "etc" / "passwd", names.users);
        parse_file(rootfs / "etc" / "group", names.groups);
        return names;
    }

    void rewrite_tar_ownership(
        const std::filesystem::path &input_tar,
        const std::filesystem::path &output_tar,
        const std::map<std::string, ArchiveOwnership> &ownership,
        const ArchiveAccountNames &account_names)
    {
        std::ifstream in(input_tar, std::ios::binary);
        if (!in)
            throw std::runtime_error(
                "Unable to open input tar: " + input_tar.string());
        std::ofstream out(output_tar, std::ios::binary | std::ios::trunc);
        if (!out)
            throw std::runtime_error(
                "Unable to open output tar: " + output_tar.string());

        std::string pax_path_override;
        std::array<char, 512> header{};
        while (in.read(header.data(), 512))
        {
            const bool all_zero = std::all_of(
                header.begin(), header.end(), [](char c) { return c == '\0'; });
            if (all_zero)
            {
                out.write(header.data(), 512);
                continue;
            }

            const char typeflag = header[156];
            const std::uint64_t size = parse_tar_octal(header.data() + 124, 12);
            const std::size_t padded_size = ((size + 511U) / 512U) * 512U;

            if (typeflag == 'x' || typeflag == 'g')
            {
                std::string pax_data(padded_size, '\0');
                if (padded_size > 0 && !in.read(pax_data.data(), static_cast<std::streamsize>(padded_size)))
                    throw std::runtime_error("Unexpected EOF reading PAX data");
                if (typeflag == 'x')
                {
                    std::size_t pos = 0;
                    while (pos < size)
                    {
                        const std::size_t sp = pax_data.find(' ', pos);
                        if (sp == std::string::npos)
                            break;
                        const std::size_t eq = pax_data.find('=', sp + 1);
                        const std::size_t nl = pax_data.find('\n', sp + 1);
                        if (eq != std::string::npos && nl != std::string::npos &&
                            eq < nl)
                        {
                            const std::string key =
                                pax_data.substr(sp + 1, eq - sp - 1);
                            if (key == "path")
                                pax_path_override =
                                    pax_data.substr(eq + 1, nl - eq - 1);
                        }
                        pos = (nl == std::string::npos) ? size : nl + 1;
                    }
                }
                out.write(header.data(), 512);
                if (padded_size > 0)
                    out.write(pax_data.data(), static_cast<std::streamsize>(padded_size));
                continue;
            }

            std::string entry_name;
            if (!pax_path_override.empty())
            {
                entry_name = pax_path_override;
                pax_path_override.clear();
            }
            else
            {
                const std::string prefix(
                    header.data() + 345,
                    strnlen(header.data() + 345, 155));
                const std::string name(
                    header.data(),
                    strnlen(header.data(), 100));
                entry_name = prefix.empty() ? name : (prefix + "/" + name);
            }

            const std::string norm_path = normalize_tar_path(entry_name);
            if (const auto it = ownership.find(norm_path); it != ownership.end())
            {
                write_tar_octal(header.data() + 108, 8, it->second.uid);
                write_tar_octal(header.data() + 116, 8, it->second.gid);
                std::memset(header.data() + 265, 0, 32);
                std::memset(header.data() + 297, 0, 32);
                if (const auto uit = account_names.users.find(it->second.uid);
                    uit != account_names.users.end())
                {
                    std::strncpy(header.data() + 265, uit->second.c_str(), 31);
                }
                if (const auto git = account_names.groups.find(it->second.gid);
                    git != account_names.groups.end())
                {
                    std::strncpy(header.data() + 297, git->second.c_str(), 31);
                }
                update_tar_checksum(header);
            }

            out.write(header.data(), 512);
            if (padded_size > 0)
            {
                std::vector<char> payload(padded_size, '\0');
                if (!in.read(payload.data(), static_cast<std::streamsize>(padded_size)))
                    throw std::runtime_error("Unexpected EOF reading tar payload");
                out.write(payload.data(), static_cast<std::streamsize>(padded_size));
            }
        }
        out.flush();
        if (!out)
            throw std::runtime_error(
                "Failed writing output tar: " + output_tar.string());
    }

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
                fs::permissions(dst, static_cast<fs::perms>(entry.mode),
                                fs::perm_options::replace, ec);
            }
            else if (entry.type == "symlink")
            {
                const fs::path target = fs::read_symlink(src);
                fs::create_symlink(target, dst);
            }
            else if (entry.type == "file")
            {
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing);
                fs::permissions(dst, static_cast<fs::perms>(entry.mode),
                                fs::perm_options::replace, ec);
                total_size_bytes += entry.size;
            }
            else
            {
                continue;
            }

            ownership[entry.path] = ArchiveOwnership{entry.uid, entry.gid};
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
                          "--null",
                          "-T",
                          list_file.string(),
                          "-C",
                          data_root.string(),
                          "-cf",
                          raw_tar.string()}) != 0)
        {
            throw std::runtime_error("tar failed while staging " + node.node_id);
        }

        const fs::path owned_tar = staging.path / "owned.tar";
        const ArchiveAccountNames account_names =
            load_archive_account_names(norm_rootfs);
        rewrite_tar_ownership(raw_tar, owned_tar, ownership, account_names);

        if (options.format == PackageFormat::TarZst)
        {
            const fs::path out_file =
                options.output_dir /
                (pkg_name + "-" + version + "-" + options.target_arch + ".tar.zst");
            if (run_external({"zstd", "-q", "-f", owned_tar.string(), "-o",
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
                    const fs::path file_on_disk = data_root / rel;
                    if (fs::exists(file_on_disk))
                        md5s << compute_file_md5(file_on_disk) << "  " << rel << '\n';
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
                run_external({"zstd", "-q", "-f", owned_tar.string(), "-o",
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
                          owned_tar.string()}) != 0)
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
