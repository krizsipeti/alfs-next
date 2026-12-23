#include "alfs/runner/PackageManifest.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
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
#include "PackageManifestDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace detail
{
} // namespace detail

namespace detail
{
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
} // namespace detail

namespace
{
} // namespace

namespace
{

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

} // namespace

namespace detail
{
} // namespace detail

namespace detail
{
bool is_same_or_under(const std::filesystem::path &candidate, const std::filesystem::path &excluded)
{
    return core::is_same_or_below(candidate, excluded);
}
} // namespace detail

namespace
{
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
/// @brief Reads the owners a manifest takes from the rootfs's ownership map.
/// @param rootfs Root filesystem whose map is read (inside it).
/// @param owners Where the manifest takes the owners from.
/// @return The map's rows; empty for real owners or a rootfs without a map.
/// @throws std::runtime_error If the map cannot be read or a row is malformed.
std::map<std::string, ArchiveOwnership> manifest_ownership(const std::filesystem::path &rootfs,
                                                           ManifestOwners owners)
{
    if (owners == ManifestOwners::Real)
        return {};
    return detail::recorded_ownership(rootfs, {});
}

/// @brief Fills owner and SHA-256 of a tracked rootfs entry.
/// @param tracked Entry with path and type set.
/// @param norm_rootfs Normalized rootfs.
/// @param ownership_map Rootless ownership map (unused when real owners are used).
/// @param owners Whether the owners come from disk or from @p ownership_map.
/// @throws std::runtime_error If a readable file cannot be hashed.
void fill_owner_and_digest(TrackedFile &tracked, const std::filesystem::path &norm_rootfs,
                           const std::map<std::string, ArchiveOwnership> &ownership_map,
                           ManifestOwners owners)
{
    const std::string &path = tracked.path;
    if (owners == ManifestOwners::Real)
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
/// @param owners Whether the owners come from disk or from the rootfs's ownership map.
/// @return Changed entries sorted by normalized in-root path.
/// @throws std::runtime_error If a directly readable file cannot be hashed or inspected, or
///     the ownership map cannot be read.
PackageManifest compute_package_manifest(std::string_view node_id, std::string_view node_hash,
                                         const std::filesystem::path &rootfs,
                                         const RootfsSnapshot &before, const RootfsSnapshot &after,
                                         ManifestOwners owners)
{
    PackageManifest manifest;
    manifest.node_id = std::string(node_id);
    manifest.node_hash = std::string(node_hash);

    const auto ownership_map = manifest_ownership(rootfs, owners);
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

        fill_owner_and_digest(tracked, norm_rootfs, ownership_map, owners);

        manifest.files.push_back(std::move(tracked));
    }

    std::ranges::sort(manifest.files, [](const TrackedFile &lhs, const TrackedFile &rhs)
                      { return lhs.path < rhs.path; });

    return manifest;
}

PackageManifest compute_manifest_for_paths(std::string_view node_id, std::string_view node_hash,
                                           const std::filesystem::path &rootfs,
                                           const std::vector<std::pair<std::string, bool>> &paths,
                                           ManifestOwners owners,
                                           const std::vector<std::string> &excluded)
{
    PackageManifest manifest;
    manifest.node_id = std::string(node_id);
    manifest.node_hash = std::string(node_hash);
    const auto ownership_map = manifest_ownership(rootfs, owners);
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
        fill_owner_and_digest(tracked, norm_rootfs, ownership_map, owners);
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

} // namespace alfs::runner
