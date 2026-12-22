#include "alfs/runner/PackageManifest.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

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
            throw std::runtime_error("Failed to read file for SHA-256: " + core::errno_text(errno));
        }
        if (EVP_DigestUpdate(ctx, buffer.data(), static_cast<std::size_t>(count)) != 1)
        {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("Failed to update EVP_sha256");
        }
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, digest.data(), &digest_len) != 1)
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
    explicit TemporaryOwnerReadFile(std::filesystem::path path)
        : path_(std::move(path))
    {
        struct stat status{};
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
        : path_(std::move(other.path_))
        , original_mode_(other.original_mode_)
        , fd_(other.fd_)
        , mode_changed_(other.mode_changed_)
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
                    std::cerr << "[WARN] Unable to restore mode for " << path_.c_str() << ": "
                              << core::errno_text(restore_error) << '\n';
                }
                catch (...)
                {
                    // Ignored: a destructor must not throw.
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
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    /// @brief Returns the opened file descriptor.
    ///
    /// @return Readable descriptor, or -1 when opening failed.
    /// @throws None.
    [[nodiscard]] int fd() const noexcept { return fd_; }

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
[[nodiscard]] TemporaryOwnerReadFile
open_with_temporary_owner_read(const std::filesystem::path &path)
{
    return TemporaryOwnerReadFile(path);
}

/// @brief Returns true if `candidate` equals `excluded` or is inside it.
///
/// @param candidate Path being inspected.
/// @param excluded Directory prefix to exclude.
/// @return True when `candidate` matches or is a descendant of `excluded`.
/// @throws None.
bool is_same_or_under(const std::filesystem::path &candidate, const std::filesystem::path &excluded)
{
    return core::is_same_or_below(candidate, excluded);
}
} // namespace

std::string compute_file_sha256(const std::filesystem::path &file_path)
{
    const int fd = open(file_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        throw std::runtime_error("Failed to open file for SHA-256: " + file_path.string() + ": " +
                                 core::errno_text(errno));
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
bool copy_unreadable_file(const std::filesystem::path &source,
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

    const int output = open(destination.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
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

bool is_build_cache_path(std::string_view in_root_path) noexcept
{
    static constexpr std::array<std::string_view, 4> kCaches = {"/root/.cargo", "/root/.cache",
                                                                "/root/.npm", "/root/go"};
    return std::ranges::any_of(kCaches,
                               [&](std::string_view cache)
                               {
                                   return in_root_path == cache ||
                                          (in_root_path.size() > cache.size() &&
                                           in_root_path.starts_with(cache) &&
                                           in_root_path[cache.size()] == '/');
                               });
}

SnapshotScope snapshot_scope_for(bool live_system)
{
    SnapshotScope scope;
    scope.skipped = {"/proc", "/sys", "/dev", "/run", "/tmp", "/var/lib/alfs"};
    if (live_system)
    {
        scope.skipped.insert(scope.skipped.end(),
                             {"/home", "/root", "/media", "/mnt", "/lost+found", "/var/tmp"});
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
ScopeDecision classify_scope(const std::string &in_root_path, const SnapshotScope &scope)
{
    for (const std::string &skipped : scope.skipped)
    {
        if (in_root_path == skipped)
            return ScopeDecision::RecordWithoutDescending;
    }
    for (const std::string &directory : scope.directories_only)
    {
        if (in_root_path.size() > directory.size() && in_root_path.starts_with(directory) &&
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
void walk_rootfs(const std::filesystem::path &rootfs, const std::filesystem::path &sources,
                 const SnapshotScope &scope, const Visitor &visit)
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
        if (is_same_or_under(current, norm_sources) || is_same_or_under(current, norm_tmp))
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
        if (decision == ScopeDecision::DirectoriesOnly && !std::filesystem::is_directory(st))
            continue;
        visit(current, in_root_path, st);
    }
}
} // namespace

RootfsSnapshot take_rootfs_snapshot(const std::filesystem::path &rootfs,
                                    const std::filesystem::path &sources,
                                    const SnapshotScope &scope)
{
    RootfsSnapshot snapshot;
    walk_rootfs(
        rootfs, sources, scope,
        [&](const std::filesystem::path &current, const std::string &in_chroot_path,
            const std::filesystem::file_status &st)
        {
            std::error_code ec;
            SnapshotEntry entry;
            entry.mode =
                static_cast<std::uint32_t>(st.permissions() & std::filesystem::perms::mask);

            if (std::filesystem::is_symlink(st))
            {
                entry.type = "symlink";
                entry.size = 0;
                const std::filesystem::path target = std::filesystem::read_symlink(current, ec);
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
                entry.mtime_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(mtime.time_since_epoch())
                        .count();
            }
            struct stat inode{};
            if (::lstat(current.c_str(), &inode) == 0)
            {
                entry.ctime_ns = static_cast<std::int64_t>(inode.st_ctim.tv_sec) * 1'000'000'000LL +
                                 inode.st_ctim.tv_nsec;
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
        result.push_back(std::isalnum(character) != 0 || character == '-' || character == '_'
                             ? static_cast<char>(character)
                             : '-');
    return result.empty() ? "package" : result;
}

/// @brief Lists the `.json` files of a directory, sorted.
/// @param directory Directory to scan (may be missing).
/// @return Sorted manifest file paths.
/// @throws None.
std::vector<std::filesystem::path> manifest_files_in(const std::filesystem::path &directory)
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
    std::ranges::sort(files);
    return files;
}
} // namespace

std::filesystem::path manifest_store_directory(const std::filesystem::path &rootfs)
{
    return rootfs / "var" / "lib" / "alfs" / "manifests";
}

std::filesystem::path package_manifest_path(const std::filesystem::path &rootfs,
                                            std::string_view node_id)
{
    return manifest_store_directory(rootfs) / (manifest_stem(node_id) + ".json");
}

std::filesystem::path legacy_package_manifest_path(const std::filesystem::path &log_dir,
                                                   std::string_view node_id)
{
    return log_dir / "manifests" / (manifest_stem(node_id) + ".json");
}

std::filesystem::path find_package_manifest(const std::filesystem::path &rootfs,
                                            const std::filesystem::path &log_dir,
                                            std::string_view node_id)
{
    std::error_code ec;
    std::filesystem::path stored = package_manifest_path(rootfs, node_id);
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
load_package_manifests(const std::filesystem::path &rootfs, const std::filesystem::path &log_dir)
{
    std::map<std::string, std::pair<std::filesystem::path, PackageManifest>> manifests;
    for (const std::filesystem::path &directory :
         {manifest_store_directory(rootfs),
          log_dir.empty() ? std::filesystem::path{} : log_dir / "manifests"})
    {
        for (const std::filesystem::path &file : manifest_files_in(directory))
        {
            // NOLINTNEXTLINE(misc-const-correctness): moved into the map below.
            PackageManifest manifest = load_package_manifest(file);
            const std::string node_id = manifest.node_id;
            manifests.try_emplace(node_id, file, std::move(manifest));
        }
    }
    return manifests;
}

std::size_t refresh_manifest_file_digests(const std::filesystem::path &rootfs,
                                          const std::filesystem::path &log_dir,
                                          const std::set<std::string> &changed_paths)
{
    if (changed_paths.empty())
        return 0;
    std::size_t updated = 0;
    for (auto &[node_id, stored] : load_package_manifests(rootfs, log_dir))
    {
        auto &[manifest_path, manifest] = stored;
        bool changed = false;
        for (TrackedFile &entry : manifest.files)
        {
            if (entry.type != "file" || !changed_paths.contains(entry.path))
                continue;
            const std::filesystem::path host_path =
                rootfs / std::filesystem::path(entry.path).relative_path();
            struct stat file_info{};
            if (::lstat(host_path.c_str(), &file_info) != 0 || !S_ISREG(file_info.st_mode))
                continue;
            std::string digest;
            try
            {
                digest = compute_file_sha256(host_path);
            }
            catch (const std::exception &error)
            {
                std::cerr << "[WARN] Unable to refresh the SHA-256 of " << entry.path
                          << " in the manifest of " << node_id << ": " << error.what() << '\n';
                continue;
            }
            const auto size = static_cast<std::uint64_t>(file_info.st_size);
            if (digest == entry.sha256 && size == entry.size)
                continue;
            entry.sha256 = std::move(digest);
            entry.size = size;
            changed = true;
            ++updated;
        }
        if (changed)
            save_package_manifest(
                manifest, manifest_path,
                core::is_same_or_below(manifest_path, rootfs) ? rootfs : std::filesystem::path{});
    }
    return updated;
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
            save_package_manifest(manifest, stored, rootfs);
            ++moved;
        }
        std::filesystem::remove(legacy, ec);
        if (ec)
            throw std::runtime_error("Unable to delete migrated manifest " + legacy.string() +
                                     ": " + ec.message());
    }
    return moved;
}

std::uintmax_t rootfs_used_bytes(const std::filesystem::path &rootfs,
                                 const std::filesystem::path &sources, const SnapshotScope &scope)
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
void fill_owner_and_digest(TrackedFile &tracked, const std::filesystem::path &norm_rootfs,
                           const std::map<std::string, ArchiveOwnership> &ownership_map,
                           const std::filesystem::path &ownership_log)
{
    const std::string &path = tracked.path;
    if (ownership_log.empty())
    {
        // Real ownership (live system): what is on disk is the truth.
        const std::string rel = (!path.empty() && path.front() == '/') ? path.substr(1) : path;
        struct stat file_info{};
        if (::lstat((norm_rootfs / rel).c_str(), &file_info) == 0)
        {
            tracked.uid = file_info.st_uid;
            tracked.gid = file_info.st_gid;
        }
    }
    else if (const auto own_it = ownership_map.find(path); own_it != ownership_map.end())
    {
        tracked.uid = own_it->second.uid;
        tracked.gid = own_it->second.gid;
    }

    if (tracked.type == "file")
    {
        const std::string rel = (!path.empty() && path.front() == '/') ? path.substr(1) : path;
        const int fd = open((norm_rootfs / rel).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
        {
            const int open_error = errno;
            if (open_error != EACCES && open_error != EPERM)
                throw std::runtime_error("Failed to open tracked file for SHA-256: " + path + ": " +
                                         core::errno_text(open_error));
            auto readable_file = open_with_temporary_owner_read(norm_rootfs / rel);
            if (readable_file)
            {
                try
                {
                    tracked.sha256 = compute_fd_sha256(readable_file.fd());
                }
                catch (const std::exception &)
                {
                    std::cerr << "[WARN] Unable to read tracked file for SHA-256: " << path << '\n';
                }
            }
            else
            {
                std::cerr << "[WARN] Unable to read tracked file for SHA-256: " << path << '\n';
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
PackageManifest compute_package_manifest(std::string_view node_id, std::string_view node_hash,
                                         const std::filesystem::path &rootfs,
                                         const RootfsSnapshot &before, const RootfsSnapshot &after,
                                         const std::filesystem::path &ownership_log)
{
    PackageManifest manifest;
    manifest.node_id = std::string(node_id);
    manifest.node_hash = std::string(node_hash);

    const auto ownership_map = detail::parse_ownership_log(ownership_log);
    const std::filesystem::path norm_rootfs = rootfs.lexically_normal();

    for (const auto &[path, after_entry] : after)
    {
        const auto before_it = before.find(path);
        const bool changed = before_it == before.end() ||
                             before_it->second.type != after_entry.type ||
                             before_it->second.size != after_entry.size ||
                             before_it->second.mtime_ns != after_entry.mtime_ns ||
                             before_it->second.ctime_ns != after_entry.ctime_ns ||
                             before_it->second.mode != after_entry.mode ||
                             before_it->second.symlink_target != after_entry.symlink_target;
        if (!changed || is_build_cache_path(path))
            continue;

        TrackedFile tracked;
        tracked.path = path;
        tracked.type = after_entry.type;
        tracked.preexisting =
            before_it != before.end() && before_it->second.type == after_entry.type;
        tracked.size = after_entry.size;
        tracked.mode = after_entry.mode;
        tracked.symlink_target = after_entry.symlink_target;

        fill_owner_and_digest(tracked, norm_rootfs, ownership_map, ownership_log);

        manifest.files.push_back(std::move(tracked));
    }

    std::ranges::sort(manifest.files, [](const TrackedFile &lhs, const TrackedFile &rhs)
                      { return lhs.path < rhs.path; });

    return manifest;
}

PackageManifest compute_manifest_for_paths(std::string_view node_id, std::string_view node_hash,
                                           const std::filesystem::path &rootfs,
                                           const std::vector<std::pair<std::string, bool>> &paths,
                                           const std::filesystem::path &ownership_log,
                                           const std::vector<std::string> &excluded)
{
    PackageManifest manifest;
    manifest.node_id = std::string(node_id);
    manifest.node_hash = std::string(node_hash);
    const auto ownership_map = detail::parse_ownership_log(ownership_log);
    const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
    std::set<std::string> seen;
    for (const auto &[path, preexisting] : paths)
    {
        if (path.empty() || path.front() != '/' || !seen.insert(path).second ||
            is_build_cache_path(path))
            continue;
        if (std::ranges::any_of(excluded,
                                [&](const std::string &prefix)
                                {
                                    return path == prefix ||
                                           (path.size() > prefix.size() &&
                                            path.starts_with(prefix) && path[prefix.size()] == '/');
                                }))
            continue;
        const std::filesystem::path target = norm_rootfs / path.substr(1);
        struct stat info{};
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
    std::ranges::sort(manifest.files, [](const TrackedFile &lhs, const TrackedFile &rhs)
                      { return lhs.path < rhs.path; });
    return manifest;
}

void to_json(nlohmann::json &json, const TrackedFile &file)
{
    json = nlohmann::json::object();
    core::set_json_bytes(json, "path", file.path);
    json["type"] = file.type;
    json["size"] = file.size;
    json["mode"] = file.mode;
    json["uid"] = file.uid;
    json["gid"] = file.gid;
    json["sha256"] = file.sha256;
    core::set_json_bytes(json, "symlink_target", file.symlink_target);
    json["preexisting"] = file.preexisting;
}

void from_json(const nlohmann::json &json, TrackedFile &file)
{
    const TrackedFile defaults;
    // value() keeps the strict type checks of the earlier generated reader.
    file.path = core::json_bytes(json, "path", json.value("path", defaults.path));
    file.type = json.value("type", defaults.type);
    file.size = json.value("size", defaults.size);
    file.mode = json.value("mode", defaults.mode);
    file.uid = json.value("uid", defaults.uid);
    file.gid = json.value("gid", defaults.gid);
    file.sha256 = json.value("sha256", defaults.sha256);
    file.symlink_target = core::json_bytes(json, "symlink_target",
                                           json.value("symlink_target", defaults.symlink_target));
    file.preexisting = json.value("preexisting", defaults.preexisting);
}

void save_package_manifest(const PackageManifest &manifest,
                           const std::filesystem::path &manifest_path,
                           const std::filesystem::path &rootfs)
{
    const nlohmann::json json_doc = manifest;
    core::write_file_atomically(manifest_path, json_doc.dump(2) + '\n', rootfs);
}

PackageManifest load_package_manifest(const std::filesystem::path &manifest_path)
{
    std::ifstream stream(manifest_path, std::ios::binary);
    if (!stream)
        throw std::runtime_error("Failed to open manifest file: " + manifest_path.string());
    nlohmann::json json_doc;
    stream >> json_doc;
    PackageManifest manifest = json_doc.get<PackageManifest>();
    // Manifests written before build caches were left out still list them.
    std::erase_if(manifest.files,
                  [](const TrackedFile &file) { return is_build_cache_path(file.path); });
    return manifest;
}

namespace
{
/// @brief Distinct directories that have been changed by unlinks.
using ChangedDirectories = std::set<std::string>;

/// @brief Remembers a directory until its changes are durably synced.
/// @param directories Directories to sync before returning.
/// @param path Relative directory path under the rootfs.
/// @throws std::bad_alloc If the path cannot be stored.
void remember_changed_directory(ChangedDirectories &directories, const std::string &path)
{
    directories.insert(path);
}

/// @brief Durably syncs and forgets all directories changed so far.
/// @param rootfs Root directory used to resolve changed paths safely.
/// @param directories Relative directories that need syncing.
/// @throws std::runtime_error If a directory cannot be synced.
void sync_changed_directories(const std::filesystem::path &rootfs, ChangedDirectories &directories)
{
    for (const std::string &relative_path : directories)
    {
        const core::FileDescriptor directory =
            core::open_directory_in_root(rootfs, relative_path, false);
        if (!directory)
            continue;
        const std::filesystem::path display_path = rootfs / relative_path;
        int result = 0;
        do
        {
            result = ::fsync(directory.get());
        } while (result != 0 && errno == EINTR);
        if (result != 0)
            throw std::runtime_error("Failed to sync directory " + display_path.string() + ": " +
                                     core::errno_text(errno));
    }
    directories.clear();
}

/// @brief Computes the SHA-256 of a regular file below an open directory, for removal.
///
/// @details A file its owner cannot read (a rootless build's mode 0111
/// `sudo`, for one) gets owner read permission just long enough to be opened,
/// as the manifest capture does (open_with_temporary_owner_read()), so such a
/// file can still be verified unchanged and removed. The mode is changed
/// through `/proc/self/fd` of an `O_PATH` descriptor of the very inode that
/// was inspected, never through a name a link could replace.
///
/// @param parent Open directory holding the file.
/// @param name File name in @p parent.
/// @param info Status of the file, from fstatat() without following a link.
/// @return The digest, or an empty string when the file cannot be read.
/// @throws None.
std::string digest_for_removal(int parent, const std::string &name,
                               const struct stat &info) noexcept
{
    try
    {
        const core::FileDescriptor handle(
            ::openat(parent, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat current{};
        if (!handle || ::fstat(handle.get(), &current) != 0 || !S_ISREG(current.st_mode) ||
            current.st_dev != info.st_dev || current.st_ino != info.st_ino)
            return {};
        const std::string proc_path = "/proc/self/fd/" + std::to_string(handle.get());
        core::FileDescriptor file(::open(proc_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        const mode_t original_mode = current.st_mode & 07777;
        if (!file && (errno == EACCES || errno == EPERM) && current.st_uid == ::geteuid() &&
            (original_mode & S_IRUSR) == 0 &&
            ::chmod(proc_path.c_str(), original_mode | S_IRUSR) == 0)
        {
            file =
                core::FileDescriptor(::open(proc_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
            // The open descriptor keeps its read access: restore the mode at once.
            if (::chmod(proc_path.c_str(), original_mode) != 0)
                std::cerr << "[WARN] Unable to restore the mode of " << name << ": "
                          << core::errno_text(errno) << '\n';
        }
        if (!file)
            return {};
        return compute_fd_sha256(file.get());
    }
    catch (const std::exception &)
    {
        return {};
    }
}
} // namespace

std::size_t uninstall_package_manifest(const PackageManifest &manifest,
                                       const std::filesystem::path &rootfs,
                                       const std::set<std::string> &protected_paths,
                                       bool sync_directories)
{
    const std::filesystem::path norm_rootfs = rootfs.lexically_normal();
    std::vector<TrackedFile> sorted_files = manifest.files;
    std::ranges::sort(sorted_files, [](const TrackedFile &lhs, const TrackedFile &rhs)
                      { return lhs.path > rhs.path; });

    std::size_t removed_count = 0;
    ChangedDirectories changed_directories;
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

        const std::string rel_str = entry.path.front() == '/' ? entry.path.substr(1) : entry.path;
        std::filesystem::path rel = std::filesystem::path(rel_str).lexically_normal();
        if (!rel.has_filename() && rel.has_parent_path())
            rel = rel.parent_path();
        if (rel.empty() || rel == "." || rel.is_absolute() || *rel.begin() == "..")
            throw std::runtime_error("Manifest path escapes rootfs: " + entry.path);

        const std::filesystem::path target = (norm_rootfs / rel).lexically_normal();
        if (!is_same_or_under(target, norm_rootfs))
            throw std::runtime_error("Resolved manifest path escapes rootfs: " + target.string());

        // Resolve the parent inside the target, as the chroot would: a link
        // that a package planted on the way (even an absolute one) never
        // leads a removal onto the host.
        const core::FileDescriptor parent =
            core::open_directory_in_root(norm_rootfs, rel.parent_path(), false);
        if (!parent)
            continue;
        const std::string name = rel.filename().string();
        const std::string parent_path = rel.parent_path().string();
        struct stat info{};
        if (::fstatat(parent.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
        {
            const int error = errno;
            if (error == ENOENT || error == ENOTDIR)
            {
                // A previous interrupted replay may already have unlinked this entry but not
                // reached its directory fsync. Syncing even an absent manifest path makes that
                // replay durable before the journal can be removed.
                if (sync_directories)
                    remember_changed_directory(changed_directories, parent_path);
                continue;
            }
            throw std::runtime_error("Failed to stat manifest target " + target.string() + ": " +
                                     core::errno_text(error));
        }

        if (entry.type == "dir")
        {
            static const std::set<std::string> protected_system_dirs = {
                "/bin",       "/boot",      "/dev",       "/etc",           "/home",
                "/lib",       "/lib32",     "/lib64",     "/mnt",           "/opt",
                "/proc",      "/root",      "/run",       "/sbin",          "/srv",
                "/sys",       "/usr",       "/usr/bin",   "/usr/include",   "/usr/lib",
                "/usr/lib32", "/usr/lib64", "/usr/local", "/usr/local/bin", "/usr/local/lib",
                "/usr/sbin",  "/usr/share", "/var",       "/var/lib",       "/var/log"};
            if (protected_system_dirs.contains(entry.path))
                continue;
            if (!S_ISDIR(info.st_mode))
                continue;
            // Only an empty directory goes; the kernel checks that atomically. Flush any
            // children already unlinked before this directory entry can disappear.
            if (sync_directories)
                sync_changed_directories(norm_rootfs, changed_directories);
            if (::unlinkat(parent.get(), name.c_str(), AT_REMOVEDIR) == 0)
            {
                if (sync_directories)
                    remember_changed_directory(changed_directories, parent_path);
                ++removed_count;
                continue;
            }
            const int error = errno;
            if (error == ENOTEMPTY || error == EEXIST || error == ENOENT)
                continue;
            throw std::runtime_error("Failed to remove directory " + target.string() + ": " +
                                     core::errno_text(error));
        }
        // A file or a symbolic link (the directory branch always continues or throws).
        {
            // Keep any replacement whose type differs from the manifest entry.
            const bool regular_file = S_ISREG(info.st_mode);
            const bool symbolic_link = S_ISLNK(info.st_mode);
            if ((entry.type == "file" && !regular_file) ||
                (entry.type == "symlink" && !symbolic_link) ||
                (entry.type != "file" && entry.type != "symlink"))
            {
                std::cerr << "[KEEP] " << entry.path
                          << " has a different file type than recorded; not removed\n";
                continue;
            }

            if (entry.type == "file")
            {
                const bool real_digest =
                    entry.sha256.size() == 64 &&
                    entry.sha256.find_first_not_of("0123456789abcdef") == std::string::npos;
                if (!real_digest)
                {
                    std::cerr << "[KEEP] " << entry.path
                              << " has no verifiable recorded digest; not removed\n";
                    continue;
                }
                const std::string current_digest = digest_for_removal(parent.get(), name, info);
                if (current_digest.empty() || current_digest != entry.sha256)
                {
                    std::cerr << "[KEEP] " << entry.path
                              << " could not be verified unchanged; not removed\n";
                    continue;
                }
            }
            else
            {
                std::vector<char> target_buffer(entry.symlink_target.size() + 1);
                const ssize_t target_size = ::readlinkat(
                    parent.get(), name.c_str(), target_buffer.data(), target_buffer.size());
                if (target_size < 0 ||
                    static_cast<std::size_t>(target_size) != entry.symlink_target.size() ||
                    std::string_view(target_buffer.data(), static_cast<std::size_t>(target_size)) !=
                        entry.symlink_target)
                {
                    std::cerr << "[KEEP] " << entry.path
                              << " has a different or unverifiable symlink target; not removed\n";
                    continue;
                }
            }
            if (::unlinkat(parent.get(), name.c_str(), 0) == 0)
            {
                if (sync_directories)
                    remember_changed_directory(changed_directories, parent_path);
                ++removed_count;
                continue;
            }
            const int error = errno;
            if (error != ENOENT)
                throw std::runtime_error("Failed to remove file " + target.string() + ": " +
                                         core::errno_text(error));
        }
    }
    if (sync_directories)
        sync_changed_directories(norm_rootfs, changed_directories);
    return removed_count;
}
} // namespace alfs::runner
