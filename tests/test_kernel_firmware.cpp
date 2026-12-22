#include "alfs/runner/FirmwareRefs.hpp"
#include "alfs/runner/KernelFirmware.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;

/// @brief RAII guard for a unique temporary test directory.
struct TemporaryDirectory
{
    fs::path path;

    /// @brief Creates a unique directory below the system temporary directory.
    ///
    /// @throws std::filesystem::filesystem_error If the directory cannot be created.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-test-kernel-firmware");
        fs::create_directories(path);
    }

    /// @brief Removes the temporary directory and every file below it.
    ///
    /// @return None.
    /// @throws None.
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

using alfs::runner::HttpDownloadResult;
using alfs::test::require;

/// @brief Result of a fake transfer that succeeded.
/// @return A result with `ok` set.
/// @throws None.
HttpDownloadResult downloaded()
{
    HttpDownloadResult result;
    result.ok = true;
    return result;
}

/// @brief Result of a fake transfer that failed.
/// @param reason Why it failed.
/// @return A result with `ok` cleared and @p reason as the error.
/// @throws std::bad_alloc If the string cannot be allocated.
HttpDownloadResult download_failed(std::string reason)
{
    HttpDownloadResult result;
    result.error = std::move(reason);
    return result;
}

/// @brief Writes exact bytes to a file, creating parent directories.
///
/// @param path Destination file path.
/// @param content Bytes to write verbatim.
/// @return None.
/// @throws std::runtime_error If the file cannot be opened or written.
void write_file(const fs::path &path, std::string_view content)
{
    if (path.has_parent_path())
        fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to open " + path.string() + " for writing.");
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output)
        throw std::runtime_error("Unable to write " + path.string() + ".");
}

/// @brief Reads the entire contents of a file.
///
/// @param path Source file path.
/// @return File contents as a string.
/// @throws std::runtime_error If the file cannot be opened.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read " + path.string() + ".");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Checks whether a file exists and is non-empty.
///
/// @param path File path to inspect.
/// @return True when the file is a regular file with at least one byte.
/// @throws None.
bool is_non_empty_file(const fs::path &path)
{
    std::error_code error;
    if (!fs::is_regular_file(path, error) || error)
        return false;
    error.clear();
    const auto size = fs::file_size(path, error);
    return !error && size > 0;
}

/// @brief Verifies parsing of firmware entries, directory defaults, and deduplication.
///
/// @param root Temporary directory for the fixture.
/// @return None.
/// @throws std::runtime_error If parsing or assertions fail.
void test_parse_config(const fs::path &root)
{
    const fs::path config_path = root / ".config";
    write_file(config_path, "CONFIG_EXTRA_FIRMWARE=\"intel-ucode/06-3f-02 "
                            "amd-ucode/microcode_amd_fam19h.bin i915/tgl_dmc_ver2_12.bin\"\n"
                            "CONFIG_EXTRA_FIRMWARE_DIR=\"/lib/firmware\"\n");

    const alfs::runner::ExtraFirmwareConfig parsed =
        alfs::runner::parse_extra_firmware_config(config_path);
    require(parsed.firmware_dir == "/lib/firmware",
            "Explicit firmware directory must be preserved.");
    require(parsed.entries.size() == 3, "All three firmware entries must be parsed.");
    require(parsed.entries[0] == "intel-ucode/06-3f-02",
            "First firmware entry must preserve order.");
    require(parsed.entries[1] == "amd-ucode/microcode_amd_fam19h.bin",
            "Second firmware entry must preserve order.");
    require(parsed.entries[2] == "i915/tgl_dmc_ver2_12.bin",
            "Third firmware entry must preserve order.");

    const fs::path default_path = root / "default.config";
    write_file(default_path, "CONFIG_EXTRA_FIRMWARE=\"iwlwifi-cc-a0-60.ucode\"\n");
    const alfs::runner::ExtraFirmwareConfig defaulted =
        alfs::runner::parse_extra_firmware_config(default_path);
    require(defaulted.firmware_dir == "/lib/firmware",
            "Missing firmware directory must default to /lib/firmware.");
    require(defaulted.entries.size() == 1 && defaulted.entries[0] == "iwlwifi-cc-a0-60.ucode",
            "Single firmware entry must be parsed.");

    const fs::path empty_dir_path = root / "empty-dir.config";
    write_file(empty_dir_path, "CONFIG_EXTRA_FIRMWARE=\"i915/tgl_dmc_ver2_12.bin\"\n"
                               "CONFIG_EXTRA_FIRMWARE_DIR=\"\"\n");
    const alfs::runner::ExtraFirmwareConfig empty_dir =
        alfs::runner::parse_extra_firmware_config(empty_dir_path);
    require(empty_dir.firmware_dir == "/lib/firmware",
            "Empty firmware directory must default to /lib/firmware.");

    const fs::path dedup_path = root / "dedup.config";
    write_file(dedup_path, "CONFIG_EXTRA_FIRMWARE=\"i915/a.bin i915/a.bin i915/b.bin\"\n"
                           "CONFIG_EXTRA_FIRMWARE_DIR=\"/usr/lib/firmware\"\n");
    const alfs::runner::ExtraFirmwareConfig deduped =
        alfs::runner::parse_extra_firmware_config(dedup_path);
    require(deduped.firmware_dir == "/usr/lib/firmware",
            "Custom firmware directory must be preserved.");
    require(deduped.entries.size() == 2 && deduped.entries[0] == "i915/a.bin" &&
                deduped.entries[1] == "i915/b.bin",
            "Duplicate entries must be deduplicated in order.");

    const fs::path unset_path = root / "unset.config";
    write_file(unset_path, "# CONFIG_EXTRA_FIRMWARE is not set\n"
                           "CONFIG_SOMETHING_ELSE=y\n");
    const alfs::runner::ExtraFirmwareConfig unset =
        alfs::runner::parse_extra_firmware_config(unset_path);
    require(unset.entries.empty(), "Unset firmware entries must produce an empty list.");
    require(unset.firmware_dir == "/lib/firmware",
            "Unset firmware directory must default to /lib/firmware.");
}

/// @brief Verifies that path-traversal and malformed entries are rejected.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If rejection or assertions fail.
void test_reject_traversal(const fs::path &root)
{
    const std::vector<std::string> invalid_entries = {
        "../foo", "/etc/passwd", "a/../b", "a/./b", "a\\b", "a//b", "a/",
    };
    for (std::size_t index = 0; index < invalid_entries.size(); ++index)
    {
        const fs::path config_path = root / ("invalid-" + std::to_string(index) + ".config");
        write_file(config_path, "CONFIG_EXTRA_FIRMWARE=\"" + invalid_entries[index] + "\"\n");
        bool rejected = false;
        try
        {
            (void)alfs::runner::parse_extra_firmware_config(config_path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        require(rejected, "Path-traversal firmware entries must be rejected.");
    }

    const fs::path nul_path = root / "nul.config";
    {
        std::string content = "CONFIG_EXTRA_FIRMWARE=\"a";
        content.push_back('\0');
        content += "b\"\n";
        write_file(nul_path, content);
    }
    bool nul_rejected = false;
    try
    {
        (void)alfs::runner::parse_extra_firmware_config(nul_path);
    }
    catch (const std::runtime_error &)
    {
        nul_rejected = true;
    }
    require(nul_rejected, "Firmware entries containing NUL bytes must be rejected.");

    bool empty_rejected = false;
    try
    {
        (void)alfs::runner::resolve_firmware_destination(root, "/lib/firmware", "");
    }
    catch (const std::runtime_error &)
    {
        empty_rejected = true;
    }
    require(empty_rejected, "Empty firmware entries must be rejected.");

    bool dir_traversal_rejected = false;
    try
    {
        (void)alfs::runner::resolve_firmware_destination(root, "/../../etc", "passwd");
    }
    catch (const std::runtime_error &)
    {
        dir_traversal_rejected = true;
    }
    require(dir_traversal_rejected, "Firmware directories must not escape the rootfs either.");

    const std::vector<std::string> invalid_directories = {
        "/lib/../firmware",
        "/lib\\firmware",
        std::string("/lib/firmware\0hidden", sizeof("/lib/firmware\0hidden") - 1),
    };
    for (const std::string &directory : invalid_directories)
    {
        bool invalid_rejected = false;
        try
        {
            (void)alfs::runner::resolve_firmware_destination(root, directory, "i915/blob.bin");
        }
        catch (const std::runtime_error &)
        {
            invalid_rejected = true;
        }
        require(invalid_rejected,
                "Firmware directories with traversal, backslashes, or NUL must be rejected.");
    }
}

/// @brief Verifies upstream URL ordering for Intel and non-Intel blobs.
///
/// @return None.
/// @throws std::runtime_error If URL ordering assertions fail.
void test_candidate_urls()
{
    const std::vector<std::string> intel =
        alfs::runner::candidate_firmware_urls("intel-ucode/06-3f-02");
    require(intel == std::vector<std::string>{"https://raw.githubusercontent.com/intel/"
                                              "Intel-Linux-Processor-Microcode-Data-Files/"
                                              "microcode-20261110/intel-ucode/06-3f-02"},
            "Intel firmware must come from Intel's repository at the default microcode tag.");

    const std::vector<std::string> amd =
        alfs::runner::candidate_firmware_urls("amd-ucode/microcode_amd_fam19h.bin");
    require(amd.size() == 2, "AMD firmware must expose two candidates.");
    require(amd[0] == "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/"
                      "plain/amd-ucode/microcode_amd_fam19h.bin?h=20261124",
            "AMD firmware must prefer kernel.org at the default release tag.");
    require(amd[1] == "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/20261124/amd-ucode/"
                      "microcode_amd_fam19h.bin",
            "AMD firmware must fall back to GitLab at the same tag.");

    alfs::core::FirmwareSettings pinned;
    pinned.revision = "20250101";
    pinned.intel_microcode_revision = "microcode-20250101";
    const std::vector<std::string> i915 =
        alfs::runner::candidate_firmware_urls("i915/tgl_dmc_ver2_12.bin", pinned);
    require(i915 == std::vector<std::string>{"https://git.kernel.org/pub/scm/linux/kernel/git/"
                                             "firmware/linux-firmware.git/plain/i915/"
                                             "tgl_dmc_ver2_12.bin?h=20250101",
                                             "https://gitlab.com/kernel-firmware/linux-firmware/"
                                             "-/raw/20250101/i915/tgl_dmc_ver2_12.bin"},
            "A configured release tag must be used by every candidate.");
    require(alfs::runner::candidate_firmware_urls("intel-ucode/06-3f-02", pinned)
                    .front()
                    .find("/microcode-20250101/") != std::string::npos,
            "A configured Intel microcode tag must be used.");
}

/// @brief Verifies cache hits, URL fallback, atomic writes, and `lib -> usr/lib` staging.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If staging or assertions fail.
void test_cache_and_staging(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path cache = root / "cache";
    fs::create_directories(rootfs / "usr" / "lib");
    fs::create_symlink("usr/lib", rootfs / "lib");

    const fs::path destination = alfs::runner::resolve_firmware_destination(
        rootfs, "/lib/firmware", "i915/tgl_dmc_ver2_12.bin");
    require(destination == rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin",
            "Destination must map /lib/firmware into usr/lib/firmware.");

    alfs::runner::ExtraFirmwareConfig config;
    config.firmware_dir = "/lib/firmware";
    config.entries = {"i915/tgl_dmc_ver2_12.bin"};

    int downloader_calls = 0;
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    options.source_cache_dir = cache;
    options.downloader = [&](const std::string &url, const fs::path &part_path,
                             std::string_view) -> HttpDownloadResult
    {
        ++downloader_calls;
        if (url.starts_with("https://git.kernel.org/pub/scm/linux/kernel/git/firmware/"
                            "linux-firmware.git/plain/"))
            return download_failed("HTTP 404");
        require(part_path.filename().string().find(".part-") != std::string::npos,
                "Downloader must write to a temporary cache path.");
        require(!fs::exists(cache / "firmware" / "20261124" / "i915" / "tgl_dmc_ver2_12.bin"),
                "Cache destination must not appear before atomic rename.");
        write_file(part_path, "fallback-payload");
        return downloaded();
    };

    alfs::runner::ensure_kernel_firmware(config, options);
    require(downloader_calls == 2, "Fallback must try the first URL then the second URL.");
    require(is_non_empty_file(cache / "firmware" / "20261124" / "i915" / "tgl_dmc_ver2_12.bin"),
            "Fallback download must populate the firmware cache.");
    require(read_file(cache / "firmware" / "20261124" / "i915" / "tgl_dmc_ver2_12.bin") ==
                "fallback-payload",
            "Cache must contain the fallback payload.");
    require(is_non_empty_file(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin"),
            "Blob must be staged into usr/lib/firmware.");
    require(read_file(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin") ==
                "fallback-payload",
            "Staged blob must match the cache payload.");
    const fs::perms staged_mode = fs::status(destination).permissions();
    require((staged_mode & fs::perms::mask) == (fs::perms::owner_read | fs::perms::owner_write |
                                                fs::perms::group_read | fs::perms::others_read),
            "Staged firmware must have mode 0644.");

    for (const auto &entry : fs::recursive_directory_iterator(cache))
    {
        const std::string name = entry.path().filename().string();
        require(name.find(".part-") == std::string::npos,
                "Atomic cache writes must not leave temporary files behind.");
    }

    downloader_calls = 0;
    alfs::runner::ensure_kernel_firmware(config, options);
    require(downloader_calls == 0, "Already staged blobs must skip the downloader.");

    fs::remove(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin");
    downloader_calls = 0;
    alfs::runner::ensure_kernel_firmware(config, options);
    require(downloader_calls == 0, "Cache hits must not invoke the downloader.");
    require(is_non_empty_file(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin"),
            "Cache hits must restage the blob into the rootfs.");
}

/// @brief Verifies dry-run logging, zero-byte refusal, and total failure reporting.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If dry-run or failure assertions fail.
void test_dry_run_and_failures(const fs::path &root)
{
    const fs::path rootfs = root / "dry-rootfs";
    const fs::path cache = root / "dry-cache";
    fs::create_directories(rootfs);

    alfs::runner::ExtraFirmwareConfig config;
    config.firmware_dir = "/lib/firmware";
    config.entries = {"intel-ucode/06-3f-02"};

    int downloader_calls = 0;
    alfs::runner::FirmwareStagingOptions dry_options;
    dry_options.rootfs_dir = rootfs;
    dry_options.source_cache_dir = cache;
    dry_options.dry_run = true;
    dry_options.downloader = [&](const std::string &, const fs::path &,
                                 std::string_view) -> HttpDownloadResult
    {
        ++downloader_calls;
        return downloaded();
    };
    alfs::runner::ensure_kernel_firmware(config, dry_options);
    require(downloader_calls == 0, "Dry runs must not download firmware.");
    require(!fs::exists(cache / "firmware" / "microcode-20261110" / "intel-ucode" / "06-3f-02"),
            "Dry runs must not write cache entries.");
    require(!fs::exists(rootfs / "lib" / "firmware" / "intel-ucode" / "06-3f-02"),
            "Dry runs must not stage firmware blobs.");

    alfs::runner::FirmwareStagingOptions zero_options;
    zero_options.rootfs_dir = rootfs;
    zero_options.source_cache_dir = cache;
    zero_options.downloader = [](const std::string &, const fs::path &part_path,
                                 std::string_view) -> HttpDownloadResult
    {
        write_file(part_path, "");
        return downloaded();
    };
    bool zero_rejected = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, zero_options);
    }
    catch (const std::runtime_error &error)
    {
        zero_rejected = true;
        const std::string message = error.what();
        require(message.find("intel-ucode/06-3f-02") != std::string::npos,
                "Failure message must list the blob path.");
        require(message.find("https://raw.githubusercontent.com/intel/"
                             "Intel-Linux-Processor-Microcode-Data-Files/microcode-20261110/"
                             "intel-ucode/06-3f-02") != std::string::npos,
                "Failure message must list attempted URLs.");
        require(message.find("CONFIG_EXTRA_FIRMWARE") != std::string::npos,
                "Failure message must hint at clearing CONFIG_EXTRA_FIRMWARE.");
    }
    require(zero_rejected, "Zero-byte downloads must be refused.");
    require(!fs::exists(cache / "firmware" / "microcode-20261110" / "intel-ucode" / "06-3f-02"),
            "Zero-byte downloads must not populate the cache.");

    alfs::runner::FirmwareStagingOptions failing_options;
    failing_options.rootfs_dir = rootfs;
    failing_options.source_cache_dir = cache;
    failing_options.downloader = [](const std::string &, const fs::path &,
                                    std::string_view) -> HttpDownloadResult
    {
        return download_failed("HTTP 404");
    };
    bool failed = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, failing_options);
    }
    catch (const std::runtime_error &error)
    {
        failed = true;
        const std::string message = error.what();
        require(message.find("intel-ucode/06-3f-02") != std::string::npos,
                "Failure message must list the blob path.");
        require(message.find("/microcode-20261110/intel-ucode/06-3f-02") != std::string::npos,
                "Failure message must list attempted URLs.");
    }
    require(failed, "Total download failure must throw.");
}

/// @brief Verifies listing, sorting, and resolving firmware revisions, online and offline.
///
/// @param root Temporary directory for the cache fixture.
/// @return None.
/// @throws std::runtime_error If a revision resolves differently than documented.
void test_firmware_revisions(const fs::path &root)
{
    using alfs::runner::FirmwareRef;
    using alfs::runner::FirmwareRepo;
    const std::string a(40, 'a');
    const std::string b(40, 'b');
    const std::string c(40, 'c');
    const std::string d(40, 'd');
    const std::vector<FirmwareRef> refs = alfs::runner::parse_firmware_refs(
        a + "\trefs/heads/main\n" + b + "\trefs/tags/20250101\n" + c + "\trefs/tags/20250101^{}\n" +
        d + "\trefs/tags/20261124\n" + a + "\trefs/tags/not-a-release\n" + b +
        "\trefs/pull/1/head\nwarning: noise\n");
    require(refs == std::vector<FirmwareRef>{{"main", a, false},
                                             {"20250101", c, true},
                                             {"20261124", d, true},
                                             {"not-a-release", a, true}},
            "ls-remote output must give branches and peeled tags, each once.");
    const auto releases = alfs::runner::firmware_releases(FirmwareRepo::LinuxFirmware, refs);
    require(releases.size() == 2 && releases[0].name == "20261124" &&
                releases[1].name == "20250101",
            "Releases must be the date tags, newest first.");
    require(alfs::runner::is_firmware_release(FirmwareRepo::IntelMicrocode, "microcode-20261110") &&
                !alfs::runner::is_firmware_release(FirmwareRepo::IntelMicrocode, "20261110") &&
                !alfs::runner::is_firmware_release(FirmwareRepo::LinuxFirmware, "2026111"),
            "Release tag names must follow each repository's pattern.");

    using alfs::runner::resolve_firmware_revision;
    require(resolve_firmware_revision(FirmwareRepo::LinuxFirmware, "", refs) == "20261124",
            "An empty revision must be the newest release.");
    require(resolve_firmware_revision(FirmwareRepo::LinuxFirmware, "20250101", refs) == "20250101",
            "A tag must stay a tag.");
    require(resolve_firmware_revision(FirmwareRepo::LinuxFirmware, "main", refs) == a,
            "A branch must become its commit.");
    require(resolve_firmware_revision(FirmwareRepo::LinuxFirmware, d, refs) == d,
            "A full commit hash must stay itself.");
    bool unknown_refused = false;
    try
    {
        (void)resolve_firmware_revision(FirmwareRepo::LinuxFirmware, "no-such", refs);
    }
    catch (const std::runtime_error &error)
    {
        unknown_refused = std::string(error.what()).find("no-such") != std::string::npos;
    }
    require(unknown_refused, "An unknown revision must be refused.");

    // Online: only the listed repositories are looked up.
    std::vector<FirmwareRepo> asked;
    const alfs::runner::FirmwareRefLister online = [&](FirmwareRepo repo)
    {
        asked.push_back(repo);
        return refs; // NOLINT(performance-no-automatic-move): a captured variable is copied.
    };
    alfs::core::FirmwareSettings configured;
    configured.intel_microcode_revision = "kept";
    const auto online_result = alfs::runner::resolve_firmware_settings(
        configured, {FirmwareRepo::LinuxFirmware}, root, online);
    require(asked == std::vector<FirmwareRepo>{FirmwareRepo::LinuxFirmware} &&
                online_result.revision == "20261124" &&
                online_result.intel_microcode_revision == "kept",
            "Only the needed repositories must be resolved.");

    // Offline: the newest verified release in the cache, else the built-in fallback.
    const alfs::runner::FirmwareRefLister offline = [](FirmwareRepo) -> std::vector<FirmwareRef>
    {
        throw std::runtime_error("network is down");
    };
    const auto fallback = alfs::runner::resolve_firmware_settings(
        {}, {FirmwareRepo::LinuxFirmware, FirmwareRepo::IntelMicrocode}, root / "empty", offline);
    require(fallback.revision == alfs::core::kFallbackFirmwareRevision &&
                fallback.intel_microcode_revision == alfs::core::kFallbackIntelMicrocodeRevision,
            "Offline without a cache must use the built-in fallback releases.");
    fs::create_directories(root / "cache" / "firmware" / "20300101");
    write_file(root / "cache" / "firmware" / "20300101" / "SHA256SUMS", "");
    fs::create_directories(root / "cache" / "firmware" / "20400101"); // not verified
    const auto cached = alfs::runner::resolve_firmware_settings({}, {FirmwareRepo::LinuxFirmware},
                                                                root / "cache", offline);
    require(cached.revision == "20300101",
            "Offline must use the newest verified release in the cache.");
    alfs::core::FirmwareSettings pinned;
    pinned.revision = "20250101";
    require(alfs::runner::resolve_firmware_settings(pinned, {FirmwareRepo::LinuxFirmware},
                                                    root / "cache", offline)
                    .revision == "20250101",
            "Offline a configured revision must be used as written.");

    // `--offline` never contacts the lister at all, even one that would work.
    std::vector<FirmwareRepo> untouched_asked;
    const alfs::runner::FirmwareRefLister untouched = [&](FirmwareRepo repo)
    {
        untouched_asked.push_back(repo);
        return refs; // NOLINT(performance-no-automatic-move): a captured variable is copied.
    };
    (void)alfs::runner::resolve_firmware_settings({}, {FirmwareRepo::LinuxFirmware}, root / "cache",
                                                  untouched, true);
    require(untouched_asked.empty(), "Offline resolution must not run release discovery.");
    const auto offline_settings = alfs::runner::resolve_firmware_settings(
        {}, {FirmwareRepo::LinuxFirmware, FirmwareRepo::IntelMicrocode}, root / "empty", untouched,
        true);
    require(offline_settings.revision == alfs::core::kFallbackFirmwareRevision &&
                offline_settings.intel_microcode_revision ==
                    alfs::core::kFallbackIntelMicrocodeRevision,
            "Offline without a cache must still resolve to the built-in fallback releases.");

    // A resolved commit is requested from kernel.org with id=.
    alfs::core::FirmwareSettings commit;
    commit.revision = a;
    require(alfs::runner::candidate_firmware_urls("i915/x.bin", commit)
                .front()
                .ends_with("/plain/i915/x.bin?id=" + a),
            "A commit must be requested with id=.");
}

/// @brief Verifies the SHA-256 recorded at the first download and in `[firmware.sha256]`.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If a digest check does not behave as documented.
void test_firmware_digests(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path cache = root / "cache";
    fs::create_directories(rootfs);
    const std::string entry = "amd-ucode/microcode_amd_fam19h.bin";
    alfs::runner::ExtraFirmwareConfig config;
    config.entries = {entry};
    const fs::path staged = rootfs / "lib" / "firmware" / entry;
    const fs::path revision_dir = cache / "firmware" / "20261124";
    const fs::path cached = revision_dir / entry;

    std::string payload = "release-payload";
    int calls = 0;
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    options.source_cache_dir = cache;
    options.downloader = [&](const std::string &, const fs::path &part_path,
                             std::string_view) -> HttpDownloadResult
    {
        ++calls;
        write_file(part_path, payload);
        return downloaded();
    };
    const auto expect_failure = [&](const std::string &needle, const std::string &what)
    {
        bool thrown = false;
        try
        {
            alfs::runner::ensure_kernel_firmware(config, options);
        }
        catch (const std::runtime_error &error)
        {
            thrown = std::string(error.what()).find(needle) != std::string::npos;
        }
        require(thrown, what);
    };

    // The first download records its digest next to the cached file.
    alfs::runner::ensure_kernel_firmware(config, options);
    const std::string digest = alfs::runner::compute_file_sha256(cached);
    require(read_file(revision_dir / "SHA256SUMS") == digest + "  " + entry + "\n",
            "The first download must record its SHA-256 in SHA256SUMS.");
    require(read_file(staged) == "release-payload", "The verified file must be staged.");

    // A damaged cached copy is fetched again and checked against the record.
    write_file(cached, "damaged");
    calls = 0;
    alfs::runner::ensure_kernel_firmware(config, options);
    require(calls == 1 && read_file(cached) == "release-payload",
            "A cached copy that differs from the record must be downloaded again.");

    // A download that differs from the record stops the build and is not kept.
    write_file(cached, "damaged");
    payload = "tampered-payload";
    expect_failure("recorded at its first download",
                   "A download that differs from the recorded SHA-256 must be refused.");
    require(!fs::exists(cached), "A refused download must not stay in the cache.");
    require(read_file(staged) == "release-payload", "A refused download must not be staged.");

    // A staged copy that differs from the verified file is replaced.
    payload = "release-payload";
    alfs::runner::ensure_kernel_firmware(config, options);
    write_file(staged, "old-release");
    calls = 0;
    alfs::runner::ensure_kernel_firmware(config, options);
    require(calls == 0 && read_file(staged) == "release-payload",
            "A staged copy that differs from the verified file must be restaged from the cache.");

    // A [firmware.sha256] digest wins over the record, even on a fresh release.
    options.firmware.revision = "20250101";
    options.firmware.sha256 = {{entry, std::string(64, '0')}};
    expect_failure("[firmware.sha256]", "A configured SHA-256 must be enforced.");
    require(!fs::exists(cache / "firmware" / "20250101" / entry),
            "A file that differs from the configured SHA-256 must not be cached.");
    options.firmware.sha256 = {{entry, digest}};
    calls = 0;
    alfs::runner::ensure_kernel_firmware(config, options);
    require(calls == 1 && fs::exists(cache / "firmware" / "20250101" / "SHA256SUMS"),
            "Another release must use its own cache directory and digest list.");

    // Without a cache only [firmware.sha256] can be checked.
    alfs::runner::FirmwareStagingOptions uncached = options;
    uncached.source_cache_dir.clear();
    uncached.firmware.sha256 = {{entry, std::string(64, 'f')}};
    fs::remove(staged);
    bool uncached_refused = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, uncached);
    }
    catch (const std::runtime_error &error)
    {
        uncached_refused = std::string(error.what()).find("[firmware.sha256]") != std::string::npos;
    }
    require(uncached_refused && !fs::exists(staged),
            "Without a cache a configured SHA-256 must still be enforced.");
}

/// @brief Verifies the shared download fallback also works without a persistent cache.
///
/// @param root Temporary directory for the uncached fixture.
/// @return None.
/// @throws std::runtime_error If fallback or atomic staging fails.
void test_uncached_fallback(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    fs::create_directories(rootfs);

    alfs::runner::ExtraFirmwareConfig config;
    config.entries = {"amd-ucode/microcode_amd_fam19h.bin"};
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    int calls = 0;
    fs::path downloaded_path;
    options.downloader = [&](const std::string &url, const fs::path &part_path,
                             std::string_view) -> HttpDownloadResult
    {
        ++calls;
        downloaded_path = part_path;
        require(
            part_path.parent_path().parent_path() == fs::temp_directory_path() &&
                part_path.parent_path().filename().string().starts_with("alfs-kernel-firmware-") &&
                (fs::status(part_path.parent_path()).permissions() & fs::perms::all) ==
                    fs::perms::owner_all,
            "Uncached transfers must go to a private directory outside the rootfs.");
        require(part_path.filename().string().find(".part-") != std::string::npos,
                "Uncached transfers must write a temporary sibling.");
        if (calls == 1)
        {
            require(url.starts_with("https://git.kernel.org/"),
                    "Uncached fetch must try kernel.org first.");
            write_file(part_path, "");
            return downloaded();
        }
        require(url.starts_with("https://gitlab.com/kernel-firmware/"),
                "Uncached fetch must fall back to GitLab.");
        write_file(part_path, "uncached-payload");
        return downloaded();
    };
    alfs::runner::ensure_kernel_firmware(config, options);
    require(calls == 2, "Zero-byte first candidate must trigger fallback.");
    const fs::path destination =
        rootfs / "lib" / "firmware" / "amd-ucode" / "microcode_amd_fam19h.bin";
    require(read_file(destination) == "uncached-payload",
            "Uncached fallback must stage the second candidate.");
    require(!fs::exists(downloaded_path) && !fs::exists(downloaded_path.parent_path()),
            "Successful uncached staging must remove the host temporary blob and directory.");
    for (const auto &entry : fs::recursive_directory_iterator(rootfs))
        require(entry.path().filename().string().find(".part-") == std::string::npos,
                "Uncached transfers must not leave temporary files behind.");
}

/// @brief Verifies unsuccessful uncached fetches leave the rootfs untouched.
///
/// @param root Temporary directory for the isolated rootfs fixture.
/// @return None.
/// @throws std::runtime_error If the expected failure or cleanup checks fail.
void test_uncached_failure_leaves_rootfs_empty(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    fs::create_directories(rootfs);

    alfs::runner::ExtraFirmwareConfig config;
    config.entries = {"i915/tgl_dmc_ver2_12.bin"};
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    int calls = 0;
    std::vector<fs::path> download_paths;
    options.downloader = [&](const std::string &, const fs::path &part_path,
                             std::string_view) -> HttpDownloadResult
    {
        ++calls;
        download_paths.push_back(part_path);
        require(
            part_path.parent_path().parent_path() == fs::temp_directory_path() &&
                part_path.parent_path().filename().string().starts_with("alfs-kernel-firmware-") &&
                (fs::status(part_path.parent_path()).permissions() & fs::perms::all) ==
                    fs::perms::owner_all,
            "Failed uncached fetch must download to a private directory outside the rootfs.");
        write_file(part_path, "partial-download");
        return download_failed("HTTP 404");
    };

    bool failed = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, options);
    }
    catch (const std::runtime_error &)
    {
        failed = true;
    }
    require(failed, "All failed upstream URLs must raise an error.");
    require(calls == 4, "Both upstream URLs, then both WHENCE URLs, must be attempted.");
    require(download_paths.size() == 4, "Every failed candidate must use a host temporary file.");
    for (const fs::path &download_path : download_paths)
        require(!fs::exists(download_path),
                "Failed uncached downloads must remove their host temporary files.");
    require(fs::is_empty(rootfs),
            "Failed uncached downloads must not create rootfs directories or files.");
    require(!fs::exists(rootfs / "lib" / "firmware"),
            "Failed uncached downloads must not create a firmware directory.");
}

/// @brief Verifies that symlink escapes from the rootfs are rejected.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If escape detection or assertions fail.
void test_symlink_escape(const fs::path &root)
{
    const fs::path rootfs = root / "escape-rootfs";
    const fs::path outside = root / "outside";
    fs::create_directories(rootfs);
    fs::create_directories(outside);
    fs::create_symlink(outside, rootfs / "lib");

    bool rejected = false;
    try
    {
        (void)alfs::runner::resolve_firmware_destination(rootfs, "/lib/firmware",
                                                         "i915/tgl_dmc_ver2_12.bin");
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    require(rejected, "Symlink escapes from the rootfs must be rejected.");

    fs::remove(rootfs / "lib");
    fs::create_directories(rootfs / "lib" / "firmware");
    fs::create_symlink(outside, rootfs / "lib" / "firmware" / "i915");
    rejected = false;
    try
    {
        (void)alfs::runner::resolve_firmware_destination(rootfs, "/lib/firmware",
                                                         "i915/tgl_dmc_ver2_12.bin");
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    require(rejected, "Nested firmware symlinks escaping the rootfs must be rejected.");
}

/// @brief Verifies that `--offline` reuses staged and cached blobs and never fetches.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If an offline refusal or assertion fails.
void test_offline_staging(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path cache = root / "cache";
    fs::create_directories(rootfs / "usr" / "lib");
    fs::create_symlink("usr/lib", rootfs / "lib");

    alfs::runner::ExtraFirmwareConfig config;
    config.firmware_dir = "/lib/firmware";
    config.entries = {"i915/tgl_dmc_ver2_12.bin"};

    int downloader_calls = 0;
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    options.source_cache_dir = cache;
    options.offline = true;
    options.downloader = [&](const std::string &, const fs::path &,
                             std::string_view) -> HttpDownloadResult
    {
        ++downloader_calls;
        return {};
    };

    // A blob that is neither staged nor cached fails without a fetch attempt.
    bool refused = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, options);
    }
    catch (const std::runtime_error &error)
    {
        const std::string message = error.what();
        refused = message.find("--offline refuses this build") != std::string::npos &&
                  message.find("i915/tgl_dmc_ver2_12.bin") != std::string::npos;
    }
    require(refused, "Offline must refuse a firmware blob that is missing everywhere.");
    require(downloader_calls == 0, "Offline must not attempt to download a missing blob.");
    require(
        !is_non_empty_file(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin"),
        "A refused blob must not be staged.");

    // A complete local cache stages the blob without any transfer.
    const fs::path revision_dir = cache / "firmware" / "20261124" / "i915";
    fs::create_directories(revision_dir);
    write_file(revision_dir / "tgl_dmc_ver2_12.bin", "cached-payload");
    alfs::runner::ensure_kernel_firmware(config, options);
    require(downloader_calls == 0, "A complete cache must not invoke the downloader.");
    require(read_file(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin") ==
                "cached-payload",
            "Offline must stage the cached blob into the rootfs.");

    // Without a source cache an unstaged blob is refused the same way.
    const fs::path bare_rootfs = root / "bare-rootfs";
    fs::create_directories(bare_rootfs / "usr" / "lib");
    fs::create_symlink("usr/lib", bare_rootfs / "lib");
    alfs::runner::FirmwareStagingOptions no_cache;
    no_cache.rootfs_dir = bare_rootfs;
    no_cache.offline = true;
    no_cache.downloader = [&](const std::string &, const fs::path &,
                              std::string_view) -> HttpDownloadResult
    {
        ++downloader_calls;
        return {};
    };
    refused = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, no_cache);
    }
    catch (const std::runtime_error &error)
    {
        refused =
            std::string(error.what()).find("--offline refuses this build") != std::string::npos;
    }
    require(refused, "Offline without a cache must refuse an unstaged blob.");
    require(downloader_calls == 0, "Offline without a cache must not download either.");

    // An already staged blob is kept without a fetch.
    downloader_calls = 0;
    alfs::runner::FirmwareStagingOptions staged_only;
    staged_only.rootfs_dir = rootfs;
    staged_only.offline = true;
    staged_only.downloader = options.downloader;
    alfs::runner::ensure_kernel_firmware(config, staged_only);
    require(downloader_calls == 0, "An already staged blob must be kept offline.");
}

/// @brief Verifies reading WHENCE links and following them to repository files.
///
/// @return None.
/// @throws std::runtime_error If an assertion fails.
void test_firmware_links()
{
    const alfs::runner::FirmwareLinks links = alfs::runner::parse_firmware_links(
        "File: intel/iwlwifi/iwlwifi-cc-a0-77.ucode\n"
        "Link: iwlwifi-cc-a0-77.ucode -> intel/iwlwifi/iwlwifi-cc-a0-77.ucode\n"
        "Link: brcm/BCM-0a5c-6410.hcd -> BCM-0bb4-0306.hcd\r\n"
        "Link: nvidia/tu104/gsp -> ../tu102/gsp\n"
        "Link: nvidia/ad104 -> ad102\n"
        "Link: \"old name.bin\" -> \"new name.bin\"\n"
        "Link: chain/a.bin -> b.bin\n"
        "Link: chain/b.bin -> c.bin\n"
        "Link: loop/a -> b\n"
        "Link: loop/b -> a\n"
        "Link: escape.bin -> ../outside.bin\n"
        "Link: absolute.bin -> /etc/passwd\n"
        "Link: no-arrow.bin\n"
        "Licence: Redistributable. Link: not/a/link -> x\n");
    require(links.size() == 11, "Every Link line with an arrow must be read.");
    require(!links.contains("no-arrow.bin"), "A Link line without an arrow must be skipped.");

    const auto resolve = [&](std::string_view path)
    {
        return alfs::runner::resolve_firmware_link(path, links);
    };
    require(resolve("iwlwifi-cc-a0-77.ucode") == "intel/iwlwifi/iwlwifi-cc-a0-77.ucode",
            "A root link must lead to its target.");
    require(resolve("brcm/BCM-0a5c-6410.hcd") == "brcm/BCM-0bb4-0306.hcd",
            "A target is relative to the link's directory.");
    require(resolve("nvidia/tu104/gsp/gsp-535.113.01.bin") == "nvidia/tu102/gsp/gsp-535.113.01.bin",
            "A directory link must apply to the files below it.");
    require(resolve("nvidia/ad104/gsp/booter_load-535.113.01.bin") ==
                "nvidia/ad102/gsp/booter_load-535.113.01.bin",
            "A directory link to a sibling must apply to the files below it.");
    require(resolve("old name.bin") == "new name.bin", "Quotes must be removed from links.");
    require(resolve("chain/a.bin") == "chain/c.bin", "Chained links must be followed.");
    require(!resolve("intel/iwlwifi/iwlwifi-cc-a0-77.ucode"),
            "A path no link applies to must give no value.");
    require(!resolve("nvidia/ad1040/x.bin"), "A link must match whole path components.");

    const auto rejected = [&](std::string_view path, std::string_view needle)
    {
        try
        {
            static_cast<void>(resolve(path));
        }
        catch (const std::runtime_error &error)
        {
            return std::string(error.what()).find(needle) != std::string::npos;
        }
        return false;
    };
    require(rejected("loop/a", "loop"), "Looping links must be refused.");
    require(rejected("escape.bin", "outside the firmware tree"),
            "A link out of the firmware tree must be refused.");
    require(rejected("absolute.bin", "absolute"), "An absolute link target must be refused.");
}

/// @brief Verifies that a name kept only as a WHENCE link is fetched through its target.
///
/// @param root Temporary directory for the fixtures.
/// @return None.
/// @throws std::runtime_error If an assertion fails.
void test_linked_firmware(const fs::path &root)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path cache = root / "cache";
    fs::create_directories(rootfs);
    const fs::path revision_dir = cache / "firmware" / "20261124";

    alfs::runner::ExtraFirmwareConfig config;
    config.entries = {"iwlwifi-cc-a0-77.ucode", "intel/ibt-20-1-3.sfi",
                      "iwlwifi-QuZ-a0-hr-b0-77.ucode"};
    int whence_calls = 0;
    std::vector<std::string> requested;
    alfs::runner::FirmwareStagingOptions options;
    options.rootfs_dir = rootfs;
    options.source_cache_dir = cache;
    options.downloader = [&](const std::string &url, const fs::path &part_path,
                             std::string_view file_name) -> HttpDownloadResult
    {
        requested.push_back(url);
        require(url.find(std::string(file_name)) != std::string::npos,
                "The file name must be the one the URL serves.");
        if (url.find("/plain/WHENCE?h=20261124") != std::string::npos)
        {
            ++whence_calls;
            write_file(part_path,
                       "File: intel/iwlwifi/iwlwifi-cc-a0-77.ucode\n"
                       "Link: iwlwifi-cc-a0-77.ucode -> intel/iwlwifi/iwlwifi-cc-a0-77.ucode\n"
                       "Link: iwlwifi-QuZ-a0-hr-b0-77.ucode -> "
                       "intel/iwlwifi/iwlwifi-QuZ-a0-hr-b0-77.ucode\n");
            return downloaded();
        }
        if (url.find("/plain/intel/") != std::string::npos)
        {
            write_file(part_path, "payload of " + std::string(file_name));
            return downloaded();
        }
        return download_failed("HTTP 404");
    };

    alfs::runner::ensure_kernel_firmware(config, options);
    require(whence_calls == 1, "WHENCE must be fetched once for all linked names.");
    require(read_file(rootfs / "lib" / "firmware" / "iwlwifi-cc-a0-77.ucode") ==
                "payload of iwlwifi-cc-a0-77.ucode",
            "A linked blob must be staged under the name the kernel asks for.");
    require(read_file(rootfs / "lib" / "firmware" / "iwlwifi-QuZ-a0-hr-b0-77.ucode") ==
                "payload of iwlwifi-QuZ-a0-hr-b0-77.ucode",
            "Every linked blob must be staged under its requested name.");
    require(read_file(rootfs / "lib" / "firmware" / "intel" / "ibt-20-1-3.sfi") ==
                "payload of ibt-20-1-3.sfi",
            "A blob the repository holds must be fetched directly.");
    require(!fs::exists(rootfs / "lib" / "firmware" / "intel" / "iwlwifi"),
            "The link target must not be staged under its own name.");
    require(is_non_empty_file(revision_dir / "iwlwifi-cc-a0-77.ucode") &&
                is_non_empty_file(revision_dir / "WHENCE"),
            "The linked blob and WHENCE must be cached under the release.");
    require(read_file(revision_dir / "SHA256SUMS").find("  iwlwifi-cc-a0-77.ucode\n") !=
                std::string::npos,
            "The digest must be recorded under the requested name.");

    // A cached WHENCE is reused, and a name that is no link reports the 404s.
    fs::remove_all(rootfs);
    fs::create_directories(rootfs);
    fs::remove(revision_dir / "iwlwifi-cc-a0-77.ucode");
    config.entries = {"iwlwifi-cc-a0-77.ucode", "missing.bin"};
    whence_calls = 0;
    bool failed = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, options);
    }
    catch (const std::runtime_error &error)
    {
        const std::string message = error.what();
        failed = message.find("'missing.bin' of release 20261124") != std::string::npos &&
                 message.find("/plain/missing.bin?h=20261124 (HTTP 404)") != std::string::npos &&
                 message.find("no link named 'missing.bin'") != std::string::npos &&
                 message.find("[firmware]") != std::string::npos;
    }
    require(failed, "A missing name must report each URL's error and the WHENCE lookup.");
    require(whence_calls == 0, "A cached WHENCE must be reused.");
    require(is_non_empty_file(rootfs / "lib" / "firmware" / "iwlwifi-cc-a0-77.ucode"),
            "A cached WHENCE must still resolve linked names.");

    // A target that cannot be fetched names both the link and its errors.
    config.entries = {"iwlwifi-cc-a0-77.ucode"};
    fs::remove(revision_dir / "iwlwifi-cc-a0-77.ucode");
    options.downloader = [](const std::string &, const fs::path &,
                            std::string_view) -> HttpDownloadResult
    {
        return download_failed("HTTP 503");
    };
    failed = false;
    try
    {
        alfs::runner::ensure_kernel_firmware(config, options);
    }
    catch (const std::runtime_error &error)
    {
        const std::string message = error.what();
        failed =
            message.find("/plain/intel/iwlwifi/iwlwifi-cc-a0-77.ucode?h=20261124 (HTTP "
                         "503)") != std::string::npos &&
            message.find("links it to 'intel/iwlwifi/iwlwifi-cc-a0-77.ucode'") != std::string::npos;
    }
    require(failed, "An unreachable link target must be reported with its errors.");
}
} // namespace

/// @brief Verifies kernel firmware parsing, URL resolution, caching, and staging.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a fixture or assertion fails unexpectedly.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const TemporaryDirectory temporary;
    const fs::path &root = temporary.path;

    cases.run("parse_config", [&] { test_parse_config(root / "parse"); });
    cases.run("reject_traversal", [&] { test_reject_traversal(root / "traversal"); });
    cases.run("candidate_urls", test_candidate_urls);
    cases.run("cache_and_staging", [&] { test_cache_and_staging(root / "staging"); });
    cases.run("dry_run_and_failures", [&] { test_dry_run_and_failures(root / "failures"); });
    cases.run("firmware_revisions", [&] { test_firmware_revisions(root / "revisions"); });
    cases.run("firmware_digests", [&] { test_firmware_digests(root / "digests"); });
    cases.run("uncached_fallback", [&] { test_uncached_fallback(root / "uncached"); });
    cases.run("uncached_failure_leaves_rootfs_empty",
              [&] { test_uncached_failure_leaves_rootfs_empty(root / "uncached-failure"); });
    cases.run("symlink_escape", [&] { test_symlink_escape(root / "escape"); });
    cases.run("offline_staging", [&] { test_offline_staging(root / "offline"); });
    cases.run("firmware_links", test_firmware_links);
    cases.run("linked_firmware", [&] { test_linked_firmware(root / "linked"); });

    return cases.finish();
}
