#pragma once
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
        /// @brief Optional host source cache; blobs are stored under `firmware/`.
        std::filesystem::path source_cache_dir;
        /// @brief When true, only logs planned actions without downloading or writing.
        bool dry_run = false;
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
    [[nodiscard]] ExtraFirmwareConfig parse_extra_firmware_config(
        const std::filesystem::path &config_path);

    /// @brief Resolves official upstream download candidates for one firmware blob.
    ///
    /// Intel microcode blobs (`intel-ucode/...`) prefer the GitHub raw mirror and
    /// fall back to kernel.org, while every other blob prefers kernel.org and falls
    /// back to GitLab.
    ///
    /// @param rel_path Firmware blob path relative to the firmware directory.
    /// @return Two candidate URLs ordered by download priority.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> candidate_firmware_urls(std::string_view rel_path);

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
    [[nodiscard]] std::filesystem::path resolve_firmware_destination(
        const std::filesystem::path &rootfs_dir,
        std::string_view firmware_dir,
        std::string_view rel_path);

    /// @brief Ensures every configured firmware blob is cached and staged into the rootfs.
    ///
    /// Skips blobs already present and non-empty at their destination, restores or
    /// downloads missing blobs through `<source_cache_dir>/firmware/<rel_path>`
    /// using atomic temp-file plus rename writes, refuses zero-byte downloads, and
    /// copies cache entries into the rootfs with mode `0644`. In dry-run mode only
    /// logs planned actions without downloading or writing files.
    ///
    /// @param config Parsed firmware directory and blob entries.
    /// @param options Rootfs, cache, dry-run, and downloader settings.
    /// @return None.
    /// @throws std::runtime_error If a blob cannot be fetched, staged, or safely resolved.
    void ensure_kernel_firmware(
        const ExtraFirmwareConfig &config,
        const FirmwareStagingOptions &options);
} // namespace alfs::runner
