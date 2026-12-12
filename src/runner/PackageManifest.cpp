#include "alfs/runner/PackageManifest.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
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
#include <sys/stat.h>
#include <sys/types.h>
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

        /// @brief Owns a descriptor and restores the regular file's original mode on destruction.
        class TemporaryOwnerReadFile
        {
        public:
            /// @brief Opens a regular file after temporarily granting its owner read access.
            ///
            /// @param path Path to inspect without following a final symlink.
            /// @return No value; an invalid descriptor indicates failure.
            /// @throws None.
            explicit TemporaryOwnerReadFile(const std::filesystem::path &path)
                : path_(path)
            {
                struct stat status
                {
                };
                if (lstat(path_.c_str(), &status) != 0 || !S_ISREG(status.st_mode))
                    return;

                const mode_t original_mode = status.st_mode & 07777;
                original_mode_ = original_mode;
                if (chmod(path_.c_str(), original_mode | S_IRUSR) != 0)
                    return;
                mode_changed_ = true;
                fd_ = open(path_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            }

            /// @brief Transfers ownership of the descriptor and mode restoration.
            ///
            /// @param other Guard being moved.
            /// @return No value.
            /// @throws None.
            TemporaryOwnerReadFile(TemporaryOwnerReadFile &&other) noexcept
                : path_(std::move(other.path_)),
                  original_mode_(other.original_mode_),
                  fd_(other.fd_),
                  mode_changed_(other.mode_changed_)
            {
                other.fd_ = -1;
                other.mode_changed_ = false;
            }

            TemporaryOwnerReadFile(const TemporaryOwnerReadFile &) = delete;
            TemporaryOwnerReadFile &operator=(const TemporaryOwnerReadFile &) = delete;
            TemporaryOwnerReadFile &operator=(TemporaryOwnerReadFile &&) = delete;

            /// @brief Restores the original mode, warns on failure, and closes the descriptor.
            /// @throws None.
            ~TemporaryOwnerReadFile() noexcept
            {
                if (mode_changed_)
                {
                    int restore_result = -1;
                    if (fd_ >= 0)
                    {
                        restore_result = fchmod(fd_, original_mode_);
                        if (restore_result != 0)
                            restore_result = chmod(path_.c_str(), original_mode_);
                    }
                    else
                    {
                        restore_result = chmod(path_.c_str(), original_mode_);
                    }

                    if (restore_result != 0)
                    {
                        const int restore_error = errno;
                        try
                        {
                            std::cerr << "[WARN] Unable to restore mode for "
                                      << path_.c_str() << ": "
                                      << std::strerror(restore_error) << '\n';
                        }
                        catch (...)
                        {
                        }
                    }
                }
                if (fd_ >= 0)
                    close(fd_);
            }

            /// @brief Returns whether the file was successfully opened.
            ///
            /// @return True when the descriptor is valid.
            /// @throws None.
            [[nodiscard]] explicit operator bool() const noexcept
            {
                return fd_ >= 0;
            }

            /// @brief Returns the opened file descriptor.
            ///
            /// @return Readable descriptor, or -1 when opening failed.
            /// @throws None.
            [[nodiscard]] int fd() const noexcept
            {
                return fd_;
            }

        private:
            std::filesystem::path path_;
            mode_t original_mode_ = 0;
            int fd_ = -1;
            bool mode_changed_ = false;
        };

        /// @brief Opens a regular file while temporarily granting owner-read permission.
        ///
        /// @param path File path; symlinks and non-regular files are rejected.
        /// @return RAII handle that restores the full original permission and special-bit mode.
        /// @throws None.
        [[nodiscard]] TemporaryOwnerReadFile open_with_temporary_owner_read(
            const std::filesystem::path &path)
        {
            return TemporaryOwnerReadFile(path);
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

    /// @brief Copies a file that cannot be directly read into a staging destination.
    ///
    /// @param source Regular source file opened with temporary owner-read permission.
    /// @param destination Staging file created with owner-only access.
    /// @return True after a complete copy, or false with the destination removed on failure.
    /// @throws None.
    bool copy_unreadable_file(
        const std::filesystem::path &source,
        const std::filesystem::path &destination)
    {
        auto remove_destination = [&destination]()
        {
            std::error_code ec;
            std::filesystem::remove(destination, ec);
        };

        const TemporaryOwnerReadFile input = open_with_temporary_owner_read(source);
        if (!input)
            return false;

        const int output = open(destination.c_str(),
                                O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                                0600);
        if (output < 0)
        {
            remove_destination();
            return false;
        }

        bool copied = true;
        std::array<unsigned char, 65536> buffer{};
        for (;;)
        {
            const ssize_t count = read(input.fd(), buffer.data(), buffer.size());
            if (count == 0)
                break;
            if (count < 0)
            {
                if (errno == EINTR)
                    continue;
                copied = false;
                break;
            }
            if (!write_all(output, buffer.data(), static_cast<std::size_t>(count)))
            {
                copied = false;
                break;
            }
        }
        if (close(output) != 0)
            copied = false;
        if (!copied)
            remove_destination();
        return copied;
    }

    SnapshotScope snapshot_scope_for(bool live_system)
    {
        SnapshotScope scope;
        scope.skipped = {"/proc", "/sys", "/dev", "/run", "/tmp", "/var/lib/alfs"};
        if (live_system)
        {
            scope.skipped.insert(scope.skipped.end(),
                                 {"/home", "/root", "/media", "/mnt", "/lost+found",
                                  "/var/tmp"});
            scope.directories_only = {"/var/log", "/var/cache", "/var/spool", "/var/mail"};
        }
        return scope;
    }

    namespace
    {
        /// @brief How a snapshot treats one in-root path.
        enum class ScopeDecision
        {
            Record,
            RecordWithoutDescending,
            DirectoriesOnly
        };

        /// @brief Classifies an in-root path against a snapshot scope.
        /// @param in_root_path Absolute in-root path such as `/var/log/x`.
        /// @param scope Snapshot scope.
        /// @return Decision for the entry.
        /// @throws None.
        ScopeDecision classify_scope(const std::string &in_root_path,
                                     const SnapshotScope &scope)
        {
            for (const std::string &skipped : scope.skipped)
            {
                if (in_root_path == skipped)
                    return ScopeDecision::RecordWithoutDescending;
            }
            for (const std::string &directory : scope.directories_only)
            {
                if (in_root_path.size() > directory.size() &&
                    in_root_path.starts_with(directory) &&
                    in_root_path[directory.size()] == '/')
                    return ScopeDecision::DirectoriesOnly;
            }
            return ScopeDecision::Record;
        }

        /// @brief Walks a rootfs honoring the sources/tmp exclusions and a scope.
        /// @param rootfs Target rootfs.
        /// @param sources Sources directory to exclude.
        /// @param scope Snapshot scope.
        /// @param visit Called with (absolute path, in-root path, status, decision).
        /// @throws None.
        template <typename Visitor>
        void walk_rootfs(const std::filesystem::path &rootfs,
                         const std::filesystem::path &sources,
                         const SnapshotScope &scope,
                         Visitor &&visit)
        {
            std::error_code ec;
            if (!std::filesystem::exists(rootfs, ec))
                return;
            const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
            const std::filesystem::path norm_sources =
                sources.empty() ? std::filesystem::path{} : sources.lexically_normal();
            const std::filesystem::path norm_tmp = (norm_rootfs / "tmp").lexically_normal();

            std::filesystem::recursive_directory_iterator it(
                norm_rootfs, std::filesystem::directory_options::skip_permission_denied, ec);
            if (ec)
                return;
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
                const std::string in_root_path = "/" + rel.generic_string();
                const ScopeDecision decision = classify_scope(in_root_path, scope);
                if (decision == ScopeDecision::RecordWithoutDescending)
                    it.disable_recursion_pending();
                const std::filesystem::file_status st = it->symlink_status(ec);
                if (ec)
                {
                    ec.clear();
                    continue;
                }
                if (decision == ScopeDecision::DirectoriesOnly &&
                    !std::filesystem::is_directory(st))
                    continue;
                visit(current, in_root_path, st);
            }
        }
    } // namespace

    RootfsSnapshot take_rootfs_snapshot(
        const std::filesystem::path &rootfs,
        const std::filesystem::path &sources,
        const SnapshotScope &scope)
    {
        RootfsSnapshot snapshot;
        walk_rootfs(rootfs, sources, scope,
                    [&](const std::filesystem::path &current,
                        const std::string &in_chroot_path,
                        const std::filesystem::file_status &st)
        {
            std::error_code ec;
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
                return;
            }

            const auto mtime = std::filesystem::last_write_time(current, ec);
            if (!ec)
            {
                entry.mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     mtime.time_since_epoch())
                                     .count();
            }
            snapshot.emplace(in_chroot_path, std::move(entry));
        });
        return snapshot;
    }

    namespace
    {
        /// @brief Maps a node ID to a file-name-safe manifest stem.
        /// @param node_id Package node identifier.
        /// @return ID with every character other than [A-Za-z0-9_-] replaced by '-'.
        /// @throws None.
        std::string manifest_stem(std::string_view node_id)
        {
            std::string result;
            result.reserve(node_id.size());
            for (const unsigned char character : node_id)
                result.push_back(std::isalnum(character) != 0 || character == '-' ||
                                         character == '_'
                                     ? static_cast<char>(character)
                                     : '-');
            return result.empty() ? "package" : result;
        }

        /// @brief Lists the `.json` files of a directory, sorted.
        /// @param directory Directory to scan (may be missing).
        /// @return Sorted manifest file paths.
        /// @throws None.
        std::vector<std::filesystem::path> manifest_files_in(
            const std::filesystem::path &directory)
        {
            std::vector<std::filesystem::path> files;
            std::error_code ec;
            if (directory.empty() || !std::filesystem::is_directory(directory, ec))
                return files;
            for (const auto &entry : std::filesystem::directory_iterator(directory, ec))
            {
                std::error_code type_error;
                if (entry.is_regular_file(type_error) && entry.path().extension() == ".json")
                    files.push_back(entry.path());
            }
            std::sort(files.begin(), files.end());
            return files;
        }
    } // namespace

    std::filesystem::path manifest_store_directory(const std::filesystem::path &rootfs)
    {
        return rootfs / "var" / "lib" / "alfs" / "manifests";
    }

    std::filesystem::path package_manifest_path(
        const std::filesystem::path &rootfs, std::string_view node_id)
    {
        return manifest_store_directory(rootfs) / (manifest_stem(node_id) + ".json");
    }

    std::filesystem::path legacy_package_manifest_path(
        const std::filesystem::path &log_dir, std::string_view node_id)
    {
        return log_dir / "manifests" / (manifest_stem(node_id) + ".json");
    }

    std::filesystem::path find_package_manifest(
        const std::filesystem::path &rootfs,
        const std::filesystem::path &log_dir,
        std::string_view node_id)
    {
        std::error_code ec;
        const std::filesystem::path stored = package_manifest_path(rootfs, node_id);
        if (std::filesystem::is_regular_file(stored, ec))
            return stored;
        if (!log_dir.empty())
        {
            const std::filesystem::path legacy = legacy_package_manifest_path(log_dir, node_id);
            if (std::filesystem::is_regular_file(legacy, ec))
                return legacy;
        }
        return {};
    }

    std::map<std::string, std::pair<std::filesystem::path, PackageManifest>>
    load_package_manifests(const std::filesystem::path &rootfs,
                           const std::filesystem::path &log_dir)
    {
        std::map<std::string, std::pair<std::filesystem::path, PackageManifest>> manifests;
        for (const std::filesystem::path &directory :
             {manifest_store_directory(rootfs),
              log_dir.empty() ? std::filesystem::path{} : log_dir / "manifests"})
        {
            for (const std::filesystem::path &file : manifest_files_in(directory))
            {
                PackageManifest manifest = load_package_manifest(file);
                const std::string node_id = manifest.node_id;
                manifests.try_emplace(node_id, file, std::move(manifest));
            }
        }
        return manifests;
    }

    std::size_t migrate_legacy_manifests(const std::filesystem::path &rootfs,
                                         const std::filesystem::path &log_dir)
    {
        if (log_dir.empty())
            return 0;
        std::size_t moved = 0;
        for (const std::filesystem::path &legacy : manifest_files_in(log_dir / "manifests"))
        {
            const PackageManifest manifest = load_package_manifest(legacy);
            const std::filesystem::path stored = package_manifest_path(rootfs, manifest.node_id);
            std::error_code ec;
            if (!std::filesystem::exists(stored, ec))
            {
                save_package_manifest(manifest, stored);
                ++moved;
            }
            std::filesystem::remove(legacy, ec);
            if (ec)
                throw std::runtime_error("Unable to delete migrated manifest " +
                                         legacy.string() + ": " + ec.message());
        }
        return moved;
    }

    std::uintmax_t rootfs_used_bytes(
        const std::filesystem::path &rootfs,
        const std::filesystem::path &sources,
        const SnapshotScope &scope)
    {
        std::uintmax_t total = 0;
        walk_rootfs(rootfs, sources, scope,
                    [&](const std::filesystem::path &current, const std::string &,
                        const std::filesystem::file_status &st)
        {
            if (!std::filesystem::is_regular_file(st))
                return;
            std::error_code ec;
            const std::uintmax_t size = std::filesystem::file_size(current, ec);
            if (!ec)
                total += size;
        });
        return total;
    }

    namespace
    {
        /// @brief Fills owner and SHA-256 of a tracked rootfs entry.
        /// @param tracked Entry with path and type set.
        /// @param norm_rootfs Normalized rootfs.
        /// @param ownership_map Rootless ownership map (unused when real owners are used).
        /// @param ownership_log Ownership log path; empty means real owners.
        /// @throws std::runtime_error If a readable file cannot be hashed.
        void fill_owner_and_digest(
            TrackedFile &tracked,
            const std::filesystem::path &norm_rootfs,
            const std::unordered_map<std::string, std::pair<std::uint64_t, std::uint64_t>>
                &ownership_map,
            const std::filesystem::path &ownership_log)
        {
            const std::string &path = tracked.path;
                if (ownership_log.empty())
                {
                    // Real ownership (live system): what is on disk is the truth.
                    const std::string rel =
                        (!path.empty() && path.front() == '/') ? path.substr(1) : path;
                    struct stat file_info
                    {
                    };
                    if (::lstat((norm_rootfs / rel).c_str(), &file_info) == 0)
                    {
                        tracked.uid = file_info.st_uid;
                        tracked.gid = file_info.st_gid;
                    }
                }
                else if (const auto own_it = ownership_map.find(path);
                         own_it != ownership_map.end())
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
                        auto readable_file = open_with_temporary_owner_read(norm_rootfs / rel);
                        if (readable_file)
                        {
                            try
                            {
                                tracked.sha256 = compute_fd_sha256(readable_file.fd());
                            }
                            catch (const std::exception &)
                            {
                                std::cerr << "[WARN] Unable to read tracked file for SHA-256: "
                                          << path << '\n';
                            }
                        }
                        else
                        {
                            std::cerr << "[WARN] Unable to read tracked file for SHA-256: "
                                      << path << '\n';
                        }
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
        }
    } // namespace

    /// @brief Builds a package manifest and hashes changed regular files.
    ///
    /// @param node_id Package node identifier.
    /// @param node_hash Content hash for the package node.
    /// @param rootfs Root filesystem containing the changed files.
    /// @param before Snapshot captured before the package build.
    /// @param after Snapshot captured after the package build.
    /// @param ownership_log Optional ownership mapping file.
    /// @return Changed entries sorted by normalized in-root path.
    /// @throws std::runtime_error If a directly readable file cannot be hashed or inspected.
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
            tracked.preexisting =
                before_it != before.end() &&
                before_it->second.type == after_entry.type;
            tracked.size = after_entry.size;
            tracked.mode = after_entry.mode;
            tracked.symlink_target = after_entry.symlink_target;

            fill_owner_and_digest(tracked, norm_rootfs, ownership_map, ownership_log);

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

    PackageManifest compute_manifest_for_paths(
        std::string_view node_id,
        std::string_view node_hash,
        const std::filesystem::path &rootfs,
        const std::vector<std::pair<std::string, bool>> &paths,
        const std::filesystem::path &ownership_log,
        const std::vector<std::string> &excluded)
    {
        PackageManifest manifest;
        manifest.node_id = std::string(node_id);
        manifest.node_hash = std::string(node_hash);
        const auto ownership_map = load_ownership_map(ownership_log);
        const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
        std::set<std::string> seen;
        for (const auto &[path, preexisting] : paths)
        {
            if (path.empty() || path.front() != '/' || !seen.insert(path).second)
                continue;
            if (std::any_of(excluded.begin(), excluded.end(),
                            [&](const std::string &prefix)
                            {
                                return path == prefix ||
                                       (path.size() > prefix.size() &&
                                        path.starts_with(prefix) && path[prefix.size()] == '/');
                            }))
                continue;
            const std::filesystem::path target = norm_rootfs / path.substr(1);
            struct stat info
            {
            };
            if (::lstat(target.c_str(), &info) != 0)
                continue; // removed again later (e.g. obsolete .la files)

            TrackedFile tracked;
            tracked.path = path;
            tracked.preexisting = preexisting;
            tracked.mode = static_cast<std::uint32_t>(info.st_mode & 07777);
            if (S_ISREG(info.st_mode))
            {
                tracked.type = "file";
                tracked.size = static_cast<std::uint64_t>(info.st_size);
            }
            else if (S_ISDIR(info.st_mode))
            {
                tracked.type = "dir";
            }
            else if (S_ISLNK(info.st_mode))
            {
                tracked.type = "symlink";
                std::error_code error;
                tracked.symlink_target = std::filesystem::read_symlink(target, error).string();
            }
            else
            {
                continue;
            }
            fill_owner_and_digest(tracked, norm_rootfs, ownership_map, ownership_log);
            manifest.files.push_back(std::move(tracked));
        }
        std::sort(manifest.files.begin(), manifest.files.end(),
                  [](const TrackedFile &lhs, const TrackedFile &rhs)
                  { return lhs.path < rhs.path; });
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
            if (entry.preexisting && entry.type != "dir")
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
                // Never delete something that is no longer what the package
                // installed: a directory now living at a file path, or a
                // regular file whose contents changed after installation.
                if (std::filesystem::is_directory(st))
                    continue;
                const bool real_digest =
                    entry.sha256.size() == 64 &&
                    entry.sha256.find_first_not_of("0123456789abcdef") ==
                        std::string::npos;
                if (entry.type == "file" && real_digest &&
                    std::filesystem::is_regular_file(st))
                {
                    std::string current_digest;
                    try
                    {
                        current_digest = compute_file_sha256(target);
                    }
                    catch (const std::exception &)
                    {
                        current_digest.clear();
                    }
                    if (!current_digest.empty() && current_digest != entry.sha256)
                    {
                        std::cerr << "[KEEP] " << entry.path
                                  << " was modified after installation; not removed\n";
                        continue;
                    }
                }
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
