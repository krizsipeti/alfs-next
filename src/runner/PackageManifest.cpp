#include "alfs/runner/PackageManifest.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Computes the lowercase hexadecimal SHA-256 digest from an open descriptor.
        ///
        /// @param fd Readable descriptor positioned at the beginning of the file.
        /// @return Lowercase hexadecimal SHA-256 digest.
        /// @throws std::runtime_error If reading or hashing fails.
        std::string compute_fd_sha256(int fd)
        {
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            if (!ctx)
                throw std::runtime_error("Failed to allocate EVP_MD_CTX");
            if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1)
            {
                EVP_MD_CTX_free(ctx);
                throw std::runtime_error("Failed to initialize EVP_sha256");
            }

            std::array<unsigned char, 65536> buffer{};
            for (;;)
            {
                const ssize_t count = read(fd, buffer.data(), buffer.size());
                if (count == 0)
                    break;
                if (count < 0)
                {
                    if (errno == EINTR)
                        continue;
                    EVP_MD_CTX_free(ctx);
                    throw std::runtime_error("Failed to read file for SHA-256: " +
                                             std::string(std::strerror(errno)));
                }
                if (EVP_DigestUpdate(ctx, buffer.data(), static_cast<std::size_t>(count)) != 1)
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
            for (unsigned int index = 0; index < digest_len; ++index)
                hex << std::setw(2) << static_cast<unsigned int>(digest[index]);
            return hex.str();
        }

        /// @brief Writes a complete buffer to a descriptor, retrying interrupted writes.
        ///
        /// @param fd Destination descriptor.
        /// @param data Buffer to write.
        /// @param size Number of bytes to write.
        /// @return True when every byte was written.
        /// @throws None.
        bool write_all(int fd, const void *data, std::size_t size)
        {
            const auto *bytes = static_cast<const unsigned char *>(data);
            std::size_t written = 0;
            while (written < size)
            {
                const ssize_t count = write(fd, bytes + written, size - written);
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    return false;
                written += static_cast<std::size_t>(count);
            }
            return true;
        }

        /// @brief Writes a procfs mapping control file from a child user namespace.
        ///
        /// @param path Procfs control file path.
        /// @param value Mapping text to write.
        /// @return True when the complete value was written.
        /// @throws None.
        bool write_proc_value(const char *path, const std::string &value)
        {
            const int fd = open(path, O_WRONLY | O_CLOEXEC);
            if (fd < 0)
                return false;
            const bool success = write_all(fd, value.data(), value.size());
            close(fd);
            return success;
        }

        /// @brief Enters a single-user namespace mapped to the invoking host UID and GID.
        ///
        /// @param host_uid Effective UID captured before fork.
        /// @param host_gid Effective GID captured before fork.
        /// @return True when setgroups and both ID mappings are installed.
        /// @throws None.
        bool enter_mapped_user_namespace(uid_t host_uid, gid_t host_gid)
        {
            return unshare(CLONE_NEWUSER) == 0 &&
                   write_proc_value("/proc/self/setgroups", "deny") &&
                   write_proc_value("/proc/self/uid_map", "0 " + std::to_string(host_uid) + " 1\n") &&
                   write_proc_value("/proc/self/gid_map", "0 " + std::to_string(host_gid) + " 1\n");
        }

        /// @brief Hashes inaccessible paths in one child mapped as the invoking host user.
        ///
        /// @param rootfs Root filesystem containing the requested paths.
        /// @param paths Relative paths to hash, in result order.
        /// @param host_uid Effective UID captured before fork.
        /// @param host_gid Effective GID captured before fork.
        /// @return One digest per input path; empty values indicate a failed fallback read.
        /// @throws std::runtime_error If pipe or process management fails.
        std::vector<std::string> hash_in_user_namespace(
            const std::filesystem::path &rootfs,
            const std::vector<std::string> &paths,
            uid_t host_uid,
            gid_t host_gid)
        {
            struct ResultRecord
            {
                std::uint32_t index;
                std::int32_t status;
                char digest[65];
            };
            int pipe_fds[2];
            if (pipe(pipe_fds) != 0)
                throw std::runtime_error("pipe() failed for namespace SHA-256 fallback");
            const pid_t child = fork();
            if (child < 0)
            {
                close(pipe_fds[0]);
                close(pipe_fds[1]);
                throw std::runtime_error("fork() failed for namespace SHA-256 fallback");
            }
            if (child == 0)
            {
                close(pipe_fds[0]);
                if (!enter_mapped_user_namespace(host_uid, host_gid))
                    _exit(1);

                for (std::size_t index = 0; index < paths.size(); ++index)
                {
                    ResultRecord record{};
                    record.index = static_cast<std::uint32_t>(index);
                    const int fd = open((rootfs / paths[index]).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                    if (fd >= 0)
                    {
                        try
                        {
                            const std::string digest = compute_fd_sha256(fd);
                            if (digest.size() < sizeof(record.digest))
                            {
                                std::copy(digest.begin(), digest.end(), record.digest);
                                record.digest[digest.size()] = '\0';
                                record.status = 0;
                            }
                            else
                                record.status = 1;
                        }
                        catch (const std::exception &)
                        {
                            record.status = 1;
                        }
                        close(fd);
                    }
                    else
                        record.status = 1;
                    if (!write_all(pipe_fds[1], &record, sizeof(record)))
                        _exit(2);
                }
                close(pipe_fds[1]);
                _exit(0);
            }

            close(pipe_fds[1]);
            std::vector<std::string> digests(paths.size());
            ResultRecord record{};
            std::size_t received = 0;
            auto *record_bytes = reinterpret_cast<unsigned char *>(&record);
            while (received < sizeof(record))
            {
                const ssize_t count = read(pipe_fds[0], record_bytes + received, sizeof(record) - received);
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    break;
                received += static_cast<std::size_t>(count);
                if (received == sizeof(record))
                {
                    if (record.index < digests.size() && record.status == 0)
                        digests[record.index] = std::string(record.digest);
                    received = 0;
                }
            }
            close(pipe_fds[0]);
            int status = 0;
            while (waitpid(child, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error("waitpid() failed for namespace SHA-256 fallback");
            }
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                std::fill(digests.begin(), digests.end(), std::string{});
            return digests;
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

    std::string compute_file_sha256(const std::filesystem::path &file_path)
    {
        const int fd = open(file_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            throw std::runtime_error("Failed to open file for SHA-256: " + file_path.string() +
                                     ": " + std::strerror(errno));
        try
        {
            const std::string digest = compute_fd_sha256(fd);
            close(fd);
            return digest;
        }
        catch (...)
        {
            close(fd);
            throw;
        }
    }

    bool copy_file_in_user_namespace(
        const std::filesystem::path &source,
        const std::filesystem::path &destination)
    {
        const uid_t host_uid = geteuid();
        const gid_t host_gid = getegid();
        const int output = open(destination.c_str(),
                                O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                                0600);
        if (output < 0)
            throw std::runtime_error("Unable to create staged file: " + destination.string() +
                                     ": " + std::strerror(errno));

        int pipe_fds[2];
        if (pipe(pipe_fds) != 0)
        {
            close(output);
            throw std::runtime_error("pipe() failed for user-namespace file copy");
        }
        const pid_t child = fork();
        if (child < 0)
        {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
            close(output);
            throw std::runtime_error("fork() failed for user-namespace file copy");
        }
        if (child == 0)
        {
            close(pipe_fds[0]);
            close(output);
            if (!enter_mapped_user_namespace(host_uid, host_gid))
                _exit(1);
            const int input = open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (input < 0)
                _exit(2);
            std::array<unsigned char, 65536> buffer{};
            for (;;)
            {
                const ssize_t count = read(input, buffer.data(), buffer.size());
                if (count == 0)
                    break;
                if (count < 0)
                {
                    if (errno == EINTR)
                        continue;
                    close(input);
                    _exit(3);
                }
                if (!write_all(pipe_fds[1], buffer.data(), static_cast<std::size_t>(count)))
                {
                    close(input);
                    _exit(4);
                }
            }
            close(input);
            close(pipe_fds[1]);
            _exit(0);
        }

        close(pipe_fds[1]);
        bool read_success = true;
        bool destination_success = true;
        std::array<unsigned char, 65536> buffer{};
        for (;;)
        {
            const ssize_t count = read(pipe_fds[0], buffer.data(), buffer.size());
            if (count == 0)
                break;
            if (count < 0)
            {
                if (errno == EINTR)
                    continue;
                read_success = false;
                break;
            }
            if (!write_all(output, buffer.data(), static_cast<std::size_t>(count)))
            {
                destination_success = false;
                break;
            }
        }
        close(pipe_fds[0]);
        close(output);
        int status = 0;
        while (waitpid(child, &status, 0) < 0)
        {
            if (errno != EINTR)
                throw std::runtime_error("waitpid() failed for user-namespace file copy");
        }
        const bool child_success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (!read_success || !child_success || !destination_success)
        {
            std::error_code ec;
            std::filesystem::remove(destination, ec);
            if (!destination_success)
                throw std::runtime_error("Unable to write staged file: " + destination.string());
            return false;
        }
        return true;
    }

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
        std::vector<std::size_t> inaccessible_indices;
        std::vector<std::string> inaccessible_paths;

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
                const int fd = open((norm_rootfs / rel).c_str(),
                                    O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0)
                {
                    const int open_error = errno;
                    if (open_error != EACCES && open_error != EPERM)
                        throw std::runtime_error("Failed to open tracked file for SHA-256: " +
                                                 path + ": " + std::strerror(open_error));
                    inaccessible_indices.push_back(manifest.files.size());
                    inaccessible_paths.push_back(rel);
                }
                else
                {
                    try
                    {
                        tracked.sha256 = compute_fd_sha256(fd);
                        close(fd);
                    }
                    catch (...)
                    {
                        close(fd);
                        throw;
                    }
                }
            }

            manifest.files.push_back(std::move(tracked));
        }

        if (!inaccessible_paths.empty())
        {
            const std::vector<std::string> digests = hash_in_user_namespace(
                norm_rootfs, inaccessible_paths, geteuid(), getegid());
            for (std::size_t index = 0; index < digests.size(); ++index)
            {
                TrackedFile &tracked = manifest.files[inaccessible_indices[index]];
                tracked.sha256 = digests[index];
                if (tracked.sha256.empty())
                    std::cerr << "[WARN] Unable to read tracked file for SHA-256: "
                              << tracked.path << '\n';
            }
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
