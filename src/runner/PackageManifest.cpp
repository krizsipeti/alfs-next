#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <openssl/evp.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace alfs::runner
{
    namespace
    {
        /// @brief Computes the lowercase hex SHA-256 digest of a regular file.
        ///
        /// @param file_path Path to the regular file to hash.
        /// @return Lowercase hexadecimal SHA-256 digest string.
        /// @throws std::runtime_error If opening or hashing the file fails.
        std::string compute_file_sha256(const std::filesystem::path &file_path)
        {
            std::ifstream stream(file_path, std::ios::binary);
            if (!stream)
                throw std::runtime_error(
                    "Failed to open file for SHA-256: " + file_path.string());

            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            if (!ctx)
                throw std::runtime_error("Failed to allocate EVP_MD_CTX");

            if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1)
            {
                EVP_MD_CTX_free(ctx);
                throw std::runtime_error("Failed to initialize EVP_sha256");
            }

            std::vector<char> buffer(65536);
            while (stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
                   stream.gcount() > 0)
            {
                if (EVP_DigestUpdate(
                        ctx,
                        buffer.data(),
                        static_cast<std::size_t>(stream.gcount())) != 1)
                {
                    EVP_MD_CTX_free(ctx);
                    throw std::runtime_error("Failed to update EVP_sha256");
                }
            }

            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned int digest_len = 0;
            if (EVP_DigestFinal_ex(ctx, digest, &digest_len) != 1)
            {
                EVP_MD_CTX_free(ctx);
                throw std::runtime_error("Failed to finalize EVP_sha256");
            }
            EVP_MD_CTX_free(ctx);

            std::ostringstream hex;
            hex << std::hex << std::setfill('0');
            for (unsigned int i = 0; i < digest_len; ++i)
                hex << std::setw(2) << static_cast<unsigned int>(digest[i]);
            return hex.str();
        }

        /// @brief Loads ownership overrides from ownership-map.tsv (last entry wins).
        ///
        /// @param ownership_log Path to the ownership-map.tsv file.
        /// @return Map from normalized in-chroot path to (uid, gid) pairs.
        /// @throws None.
        std::unordered_map<std::string, std::pair<std::uint64_t, std::uint64_t>>
        load_ownership_map(const std::filesystem::path &ownership_log)
        {
            std::unordered_map<std::string, std::pair<std::uint64_t, std::uint64_t>> result;
            std::error_code ec;
            if (ownership_log.empty() || !std::filesystem::exists(ownership_log, ec))
                return result;

            std::ifstream stream(ownership_log);
            if (!stream)
                return result;

            std::string line;
            while (std::getline(stream, line))
            {
                if (line.empty())
                    continue;
                const std::size_t first_tab = line.find('\t');
                if (first_tab == std::string::npos)
                    continue;
                const std::size_t second_tab = line.find('\t', first_tab + 1);
                if (second_tab == std::string::npos)
                    continue;

                const std::string path = line.substr(0, first_tab);
                try
                {
                    const std::uint64_t uid =
                        std::stoull(line.substr(first_tab + 1, second_tab - first_tab - 1));
                    const std::uint64_t gid =
                        std::stoull(line.substr(second_tab + 1));
                    result[path] = {uid, gid};
                }
                catch (const std::exception &)
                {
                    continue;
                }
            }
            return result;
        }

        /// @brief Returns true if `candidate` equals `excluded` or is inside it.
        ///
        /// @param candidate Path being inspected.
        /// @param excluded Directory prefix to exclude.
        /// @return True when `candidate` matches or is a descendant of `excluded`.
        /// @throws None.
        bool is_same_or_under(
            const std::filesystem::path &candidate,
            const std::filesystem::path &excluded)
        {
            if (excluded.empty())
                return false;
            const std::filesystem::path norm_cand = candidate.lexically_normal();
            const std::filesystem::path norm_excl = excluded.lexically_normal();
            auto cand_it = norm_cand.begin();
            auto excl_it = norm_excl.begin();
            while (excl_it != norm_excl.end())
            {
                if (cand_it == norm_cand.end() || *cand_it != *excl_it)
                    return false;
                ++cand_it;
                ++excl_it;
            }
            return true;
        }
    } // namespace

    RootfsSnapshot take_rootfs_snapshot(
        const std::filesystem::path &rootfs,
        const std::filesystem::path &sources)
    {
        RootfsSnapshot snapshot;
        std::error_code ec;
        if (!std::filesystem::exists(rootfs, ec))
            return snapshot;

        const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
        const std::filesystem::path norm_sources =
            sources.empty() ? std::filesystem::path{} : sources.lexically_normal();
        const std::filesystem::path norm_tmp = (norm_rootfs / "tmp").lexically_normal();

        std::filesystem::recursive_directory_iterator it(
            norm_rootfs,
            std::filesystem::directory_options::none,
            ec);
        if (ec)
            return snapshot;

        const std::filesystem::recursive_directory_iterator end;
        for (; it != end; it.increment(ec))
        {
            if (ec)
            {
                ec.clear();
                continue;
            }

            const std::filesystem::path current = it->path().lexically_normal();
            if (is_same_or_under(current, norm_sources) ||
                is_same_or_under(current, norm_tmp))
            {
                it.disable_recursion_pending();
                continue;
            }

            const std::filesystem::path rel = current.lexically_relative(norm_rootfs);
            if (rel.empty() || rel == ".")
                continue;

            const std::filesystem::file_status st = it->symlink_status(ec);
            if (ec)
            {
                ec.clear();
                continue;
            }

            SnapshotEntry entry;
            entry.mode = static_cast<std::uint32_t>(
                st.permissions() & std::filesystem::perms::mask);

            if (std::filesystem::is_symlink(st))
            {
                entry.type = "symlink";
                entry.size = 0;
                const std::filesystem::path target =
                    std::filesystem::read_symlink(current, ec);
                if (!ec)
                    entry.symlink_target = target.string();
                ec.clear();
            }
            else if (std::filesystem::is_directory(st))
            {
                entry.type = "dir";
                entry.size = 0;
            }
            else if (std::filesystem::is_regular_file(st))
            {
                entry.type = "file";
                entry.size = std::filesystem::file_size(current, ec);
                if (ec)
                {
                    entry.size = 0;
                    ec.clear();
                }
            }
            else
            {
                continue;
            }

            const auto mtime = std::filesystem::last_write_time(current, ec);
            if (!ec)
            {
                entry.mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     mtime.time_since_epoch())
                                     .count();
            }
            ec.clear();

            const std::string in_chroot_path = "/" + rel.generic_string();
            snapshot.emplace(in_chroot_path, std::move(entry));
        }

        return snapshot;
    }

    PackageManifest compute_package_manifest(
        std::string_view node_id,
        std::string_view node_hash,
        const std::filesystem::path &rootfs,
        const RootfsSnapshot &before,
        const RootfsSnapshot &after,
        const std::filesystem::path &ownership_log)
    {
        PackageManifest manifest;
        manifest.node_id = std::string(node_id);
        manifest.node_hash = std::string(node_hash);

        const auto ownership_map = load_ownership_map(ownership_log);
        const std::filesystem::path norm_rootfs = rootfs.lexically_normal();

        for (const auto &[path, after_entry] : after)
        {
            const auto before_it = before.find(path);
            const bool changed =
                before_it == before.end() ||
                before_it->second.type != after_entry.type ||
                before_it->second.size != after_entry.size ||
                before_it->second.mtime_ns != after_entry.mtime_ns ||
                before_it->second.mode != after_entry.mode ||
                before_it->second.symlink_target != after_entry.symlink_target;
            if (!changed)
                continue;

            TrackedFile tracked;
            tracked.path = path;
            tracked.type = after_entry.type;
            tracked.size = after_entry.size;
            tracked.mode = after_entry.mode;
            tracked.symlink_target = after_entry.symlink_target;

            if (const auto own_it = ownership_map.find(path); own_it != ownership_map.end())
            {
                tracked.uid = own_it->second.first;
                tracked.gid = own_it->second.second;
            }

            if (tracked.type == "file")
            {
                const std::string rel =
                    (!path.empty() && path.front() == '/') ? path.substr(1) : path;
                tracked.sha256 = compute_file_sha256(norm_rootfs / rel);
            }

            manifest.files.push_back(std::move(tracked));
        }

        std::sort(
            manifest.files.begin(),
            manifest.files.end(),
            [](const TrackedFile &lhs, const TrackedFile &rhs)
            {
                return lhs.path < rhs.path;
            });

        return manifest;
    }

    void save_package_manifest(
        const PackageManifest &manifest,
        const std::filesystem::path &manifest_path)
    {
        if (manifest_path.has_parent_path())
            std::filesystem::create_directories(manifest_path.parent_path());

        const std::filesystem::path temp_path =
            manifest_path.string() + ".tmp";
        {
            std::ofstream stream(temp_path, std::ios::binary | std::ios::trunc);
            if (!stream)
                throw std::runtime_error(
                    "Failed to open temporary manifest file: " + temp_path.string());
            const nlohmann::json json_doc = manifest;
            stream << json_doc.dump(2) << '\n';
            if (!stream)
                throw std::runtime_error(
                    "Failed to write temporary manifest file: " + temp_path.string());
        }
        std::filesystem::rename(temp_path, manifest_path);
    }

    PackageManifest load_package_manifest(
        const std::filesystem::path &manifest_path)
    {
        std::ifstream stream(manifest_path, std::ios::binary);
        if (!stream)
            throw std::runtime_error(
                "Failed to open manifest file: " + manifest_path.string());
        nlohmann::json json_doc;
        stream >> json_doc;
        return json_doc.get<PackageManifest>();
    }

    std::size_t uninstall_package_manifest(
        const PackageManifest &manifest,
        const std::filesystem::path &rootfs,
        const std::set<std::string> &protected_paths)
    {
        const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
        std::vector<TrackedFile> sorted_files = manifest.files;
        std::sort(
            sorted_files.begin(),
            sorted_files.end(),
            [](const TrackedFile &lhs, const TrackedFile &rhs)
            {
                return lhs.path > rhs.path;
            });

        std::size_t removed_count = 0;
        for (const TrackedFile &entry : sorted_files)
        {
            if (entry.path.empty() || entry.path == "/")
                continue;
            if (entry.path == "/sources" || entry.path.starts_with("/sources/") ||
                entry.path == "/tmp" || entry.path.starts_with("/tmp/"))
                continue;
            if (protected_paths.contains(entry.path))
                continue;

            const std::string rel_str =
                entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
            const std::filesystem::path rel =
                std::filesystem::path(rel_str).lexically_normal();
            if (rel.empty() || rel == "." || rel.is_absolute() ||
                *rel.begin() == "..")
                throw std::runtime_error(
                    "Manifest path escapes rootfs: " + entry.path);

            const std::filesystem::path target = (norm_rootfs / rel).lexically_normal();
            if (!is_same_or_under(target, norm_rootfs))
                throw std::runtime_error(
                    "Resolved manifest path escapes rootfs: " + target.string());

            std::error_code ec;
            const std::filesystem::file_status st =
                std::filesystem::symlink_status(target, ec);
            if (ec == std::errc::no_such_file_or_directory ||
                !std::filesystem::exists(st))
                continue;
            if (ec)
                throw std::runtime_error(
                    "Failed to stat manifest target " + target.string() + ": " +
                    ec.message());

            if (entry.type == "dir")
            {
                static const std::set<std::string> kProtectedSystemDirs = {
                    "/bin", "/boot", "/dev", "/etc", "/home", "/lib",
                    "/lib64", "/mnt", "/opt", "/proc", "/root", "/run",
                    "/sbin", "/srv", "/sys", "/usr", "/usr/bin",
                    "/usr/include", "/usr/lib", "/usr/lib64", "/usr/local",
                    "/usr/local/bin", "/usr/local/lib", "/usr/sbin",
                    "/usr/share", "/var", "/var/lib", "/var/log"};
                if (kProtectedSystemDirs.contains(entry.path))
                    continue;
                if (!std::filesystem::is_directory(st))
                    continue;
                if (!std::filesystem::is_empty(target, ec))
                {
                    if (ec)
                        throw std::runtime_error(
                            "Failed to check directory emptiness for " +
                            target.string() + ": " + ec.message());
                    continue;
                }
                if (std::filesystem::remove(target, ec))
                    ++removed_count;
                else if (ec && ec != std::errc::no_such_file_or_directory)
                    throw std::runtime_error(
                        "Failed to remove directory " + target.string() + ": " +
                        ec.message());
            }
            else
            {
                if (std::filesystem::remove(target, ec))
                    ++removed_count;
                else if (ec && ec != std::errc::no_such_file_or_directory)
                    throw std::runtime_error(
                        "Failed to remove file " + target.string() + ": " +
                        ec.message());
            }
        }
        return removed_count;
    }
} // namespace alfs::runner
