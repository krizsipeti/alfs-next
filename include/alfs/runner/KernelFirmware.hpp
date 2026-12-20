#pragma once

#include "alfs/core/FirmwareSettings.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Parsed kernel firmware settings extracted from a kernel `.config` file.
struct ExtraFirmwareConfig
{
    /// @brief In-chroot firmware directory, defaulting to `/lib/firmware`.
    std::string firmware_dir = "/lib/firmware";
    /// @brief Deduplicated firmware blob paths relative to the firmware directory.
    std::vector<std::string> entries;
};

/// @brief Downloads one firmware blob candidate to a temporary file.
///
/// The callback must write the blob bytes to @p part_path and return true on
/// success, or return false when the transfer failed. An empty callback selects
/// the libcurl downloader shared with the source prefetcher.
using FirmwareDownloader =
    std::function<bool(const std::string &url, const std::filesystem::path &part_path)>;

/// @brief Host-side options controlling firmware fetching, caching, and staging.
struct FirmwareStagingOptions
{
    /// @brief Target root filesystem receiving staged firmware blobs.
    std::filesystem::path rootfs_dir;
    /// @brief Optional host source cache; blobs are stored under `firmware/<release tag>/`.
    std::filesystem::path source_cache_dir;
    /// @brief Release tags to fetch from and expected digests (`[firmware]`).
    core::FirmwareSettings firmware;
    /// @brief When true, only logs planned actions without downloading or writing.
    bool dry_run = false;
    /// @brief When true, reuse staged and cached blobs only and refuse a fetch
    /// (`--offline`); release discovery must also stay off the network.
    bool offline = false;
    /// @brief Injectable downloader for deterministic tests; empty selects libcurl.
    FirmwareDownloader downloader;
};

/// @brief Parses `CONFIG_EXTRA_FIRMWARE` and `CONFIG_EXTRA_FIRMWARE_DIR` from a kernel `.config`.
///
/// Reads the file line by line, ignores comments and `# ... is not set` entries,
/// strips surrounding double quotes, splits the firmware list on whitespace,
/// deduplicates entries while preserving order, and validates every entry
/// strictly. An unset or empty `CONFIG_EXTRA_FIRMWARE_DIR` yields `/lib/firmware`.
///
/// @param config_path Path to the kernel `.config` file to parse.
/// @return Parsed firmware directory and validated blob entries.
/// @throws std::runtime_error If the file cannot be opened or an entry is invalid.
[[nodiscard]] ExtraFirmwareConfig
parse_extra_firmware_config(const std::filesystem::path &config_path);

/// @brief Resolves official upstream download candidates for one firmware blob.
///
/// Every URL names a release tag or commit (a 40-digit commit is requested
/// from kernel.org with `id=`), so all candidates serve the same file:
/// Intel microcode blobs (`intel-ucode/...`) come from Intel's GitHub
/// repository at the Intel microcode tag, every other blob from kernel.org and
/// then GitLab at the linux-firmware tag.
///
/// @param rel_path Firmware blob path relative to the firmware directory.
/// @param firmware Revisions from resolve_firmware_settings(); an empty one
///        means the built-in fallback release.
/// @return One (Intel) or two candidate URLs ordered by download priority.
/// @throws std::bad_alloc If the strings cannot be allocated.
[[nodiscard]] std::vector<std::string>
candidate_firmware_urls(std::string_view rel_path, const core::FirmwareSettings &firmware = {});

/// @brief Resolves the host destination path for one firmware blob under the rootfs.
///
/// Maps `/lib/firmware` to `rootfs_dir / "usr/lib/firmware"` when
/// `rootfs_dir / "lib"` is a symlink to `usr/lib`, normalizes the result, and
/// verifies that no existing symlink component escapes `rootfs_dir`.
///
/// @param rootfs_dir Target root filesystem directory.
/// @param firmware_dir In-chroot firmware directory from the kernel config.
/// @param rel_path Firmware blob path relative to the firmware directory.
/// @return Host path where the blob must be staged.
/// @throws std::runtime_error If the entry is invalid or a symlink escapes the rootfs.
[[nodiscard]] std::filesystem::path
resolve_firmware_destination(const std::filesystem::path &rootfs_dir, std::string_view firmware_dir,
                             std::string_view rel_path);

/// @brief Ensures every configured firmware blob is cached and staged into the rootfs.
///
/// Fetches each blob from its release tag into
/// `<source_cache_dir>/firmware/<tag>/<rel_path>` with atomic temp-file plus
/// rename writes, refuses zero-byte downloads, and checks its SHA-256 against
/// `[firmware.sha256]` or the digest recorded in `<tag>/SHA256SUMS` at the
/// first download (a cached copy that differs is fetched again; a download
/// that differs throws). A staged copy that differs from the verified one is
/// replaced, and cache entries are copied into the rootfs with mode `0644`.
/// Without a source cache only `[firmware.sha256]` digests are checked and an
/// existing staged blob is kept otherwise. In dry-run mode only logs planned
/// actions without downloading or writing files. With `offline` set
/// (`--offline`) staged and cached blobs are still verified and staged, but a
/// blob that would need a download is refused before any transfer.
///
/// @param config Parsed firmware directory and blob entries.
/// @param options Rootfs, cache, release, dry-run, offline, and downloader settings.
/// @return None.
/// @throws std::runtime_error If a blob cannot be fetched, verified, staged, or safely
/// resolved, or if `options.offline` would need a download.
void ensure_kernel_firmware(const ExtraFirmwareConfig &config,
                            const FirmwareStagingOptions &options);
} // namespace alfs::runner
