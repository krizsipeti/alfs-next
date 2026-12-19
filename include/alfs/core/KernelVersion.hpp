#pragma once

#include "alfs/core/BookOverrides.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace alfs::core
{
struct DistroConfig;

/// @brief File name of the version lock written by `fetch` next to `distro.toml`.
inline constexpr std::string_view kVersionLockFile = "alfs-versions.lock";

/// @brief Where kernel.org lists its current releases.
inline constexpr std::string_view kKernelReleasesUrl = "https://www.kernel.org/releases.json";

/// @brief A resolved `[system].kernel_version`, as recorded in the lock file.
struct KernelLock
{
    /// @brief The configured request: `latest`, `latest-lts`, or an explicit `X.Y[.Z]`.
    std::string request;
    /// @brief Resolved version, such as `6.18.2` or `7.4`.
    std::string version;
    /// @brief Tarball URL on kernel.org.
    std::string url;
    /// @brief SHA-256 of the tarball from kernel.org's `sha256sums.asc`.
    std::string sha256;
    /// @brief Tarball size in bytes, or 0 when the server did not report it.
    long long size_bytes = 0;
    /// @brief UTC time of the resolution (ISO 8601).
    std::string resolved_at;

    /// @brief Compares every field.
    /// @param other Lock to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const KernelLock &other) const = default;
};

/// @brief Checks a `[system].kernel_version` value.
/// @param request `book`, `latest`, `latest-lts`, or `X.Y` / `X.Y.Z` of digits.
/// @return True when the value is accepted.
/// @throws None.
[[nodiscard]] bool is_valid_kernel_request(std::string_view request);

/// @brief Tells whether a request is an explicit version rather than a keyword.
/// @param request Valid request.
/// @return True for `X.Y` and `X.Y.Z`.
/// @throws None.
[[nodiscard]] bool is_explicit_kernel_version(std::string_view request);

/// @brief Picks the version a `latest`/`latest-lts` request means in kernel.org's releases.json.
/// @details `latest` is `latest_stable.version`; `latest-lts` is the newest
/// `longterm` release. An explicit version is returned unchanged.
/// @param releases_json Text of https://www.kernel.org/releases.json.
/// @param request `latest`, `latest-lts`, or an explicit version.
/// @return The version.
/// @throws std::runtime_error If the JSON is invalid or names no such release.
[[nodiscard]] std::string pick_kernel_version(std::string_view releases_json,
                                              std::string_view request);

/// @brief Returns the kernel.org tarball URL of a version.
/// @param version `X.Y` or `X.Y.Z`.
/// @return `https://www.kernel.org/pub/linux/kernel/vX.x/linux-<version>.tar.xz`.
/// @throws None.
[[nodiscard]] std::string kernel_tarball_url(std::string_view version);

/// @brief Returns the URL of the signed `sha256sums.asc` covering a version.
/// @param version `X.Y` or `X.Y.Z`.
/// @return `https://www.kernel.org/pub/linux/kernel/vX.x/sha256sums.asc`.
/// @throws None.
[[nodiscard]] std::string kernel_sha256sums_url(std::string_view version);

/// @brief Finds a file's SHA-256 in a `sha256sum`-format listing (also clear-signed).
/// @param listing Text with `<64 hex digits>  <file name>` lines.
/// @param filename File to look for.
/// @return The lowercase digest, or nothing when the file is not listed.
/// @throws None.
[[nodiscard]] std::optional<std::string> find_sha256(std::string_view listing,
                                                     std::string_view filename);

/// @brief Returns the version lock path of a configuration.
/// @param config Configuration loaded from a file (its `config_dir` is set).
/// @return `<config_dir>/alfs-versions.lock`, or the bare name for an in-memory one.
/// @throws None.
[[nodiscard]] std::filesystem::path version_lock_path(const DistroConfig &config);

/// @brief Reads the kernel entry of a version lock file.
/// @param path Lock file.
/// @return The entry, or nothing when the file or the entry is missing.
/// @throws std::runtime_error If the file exists but is not a valid lock.
[[nodiscard]] std::optional<KernelLock> read_kernel_lock(const std::filesystem::path &path);

/// @brief Writes the kernel entry of a version lock file, keeping its other entries.
/// @details The file is replaced in one durable step (`core::write_file_atomically`).
/// @param path Lock file.
/// @param lock Entry to store.
/// @throws std::runtime_error If the file cannot be written; the old file then stays.
void write_kernel_lock(const std::filesystem::path &path, const KernelLock &lock);

/// @brief Returns the lock entry that matches the configured kernel request.
/// @details An explicit version needs a lock of the same version; `latest` and
/// `latest-lts` need a lock made for the same keyword.
/// @param config Configuration.
/// @return The entry, or nothing for `book` or when no matching entry was recorded.
/// @throws std::runtime_error If the lock file is invalid.
[[nodiscard]] std::optional<KernelLock> matching_kernel_lock(const DistroConfig &config);

/// @brief Builds the LFS/MLFS `packages.ent` overrides of a resolved kernel.
/// @details Overrides `linux-major-version`, `linux-minor-version`,
/// `linux-majmin-version`, `linux-patch-version` (empty for `X.Y`, like the
/// book's two-part alternative), `linux-version`, `linux-url`, `linux-size`,
/// and empties `linux-md5`; the tarball gets the SHA-256 checksum. With
/// @p headers_follow false the Chapter 5 API headers page keeps the book's version.
/// @param lock Resolved kernel.
/// @param headers_follow Whether `ch-tools-linux-headers` uses the new version too.
/// @return Overrides for the base book.
/// @throws None.
[[nodiscard]] BookOverrides kernel_book_overrides(const KernelLock &lock, bool headers_follow);

} // namespace alfs::core
