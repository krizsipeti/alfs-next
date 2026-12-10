#include "alfs/runner/KernelFirmware.hpp"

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
#include <vector>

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
            const auto stamp =
                std::chrono::steady_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() /
                   ("alfs-next-test-kernel-firmware-" + std::to_string(stamp));
            fs::create_directories(path);
        }

        /// @brief Removes the temporary directory and every file below it.
        ///
        /// @return None.
        /// @throws None.
        ~TemporaryDirectory()
        {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };

    /// @brief Throws when a test condition does not hold.
    ///
    /// @param condition Condition that must be true.
    /// @param message Failure description echoed through the exception.
    /// @return None.
    /// @throws std::runtime_error If the condition is false.
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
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
        return std::string(std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>());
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
        write_file(config_path,
                   "CONFIG_EXTRA_FIRMWARE=\"intel-ucode/06-3f-02 amd-ucode/microcode_amd_fam19h.bin i915/tgl_dmc_ver2_12.bin\"\n"
                   "CONFIG_EXTRA_FIRMWARE_DIR=\"/lib/firmware\"\n");

        const alfs::runner::ExtraFirmwareConfig parsed =
            alfs::runner::parse_extra_firmware_config(config_path);
        require(parsed.firmware_dir == "/lib/firmware",
                "Explicit firmware directory must be preserved.");
        require(parsed.entries.size() == 3,
                "All three firmware entries must be parsed.");
        require(parsed.entries[0] == "intel-ucode/06-3f-02",
                "First firmware entry must preserve order.");
        require(parsed.entries[1] == "amd-ucode/microcode_amd_fam19h.bin",
                "Second firmware entry must preserve order.");
        require(parsed.entries[2] == "i915/tgl_dmc_ver2_12.bin",
                "Third firmware entry must preserve order.");

        const fs::path default_path = root / "default.config";
        write_file(default_path,
                   "CONFIG_EXTRA_FIRMWARE=\"iwlwifi-cc-a0-60.ucode\"\n");
        const alfs::runner::ExtraFirmwareConfig defaulted =
            alfs::runner::parse_extra_firmware_config(default_path);
        require(defaulted.firmware_dir == "/lib/firmware",
                "Missing firmware directory must default to /lib/firmware.");
        require(defaulted.entries.size() == 1 &&
                    defaulted.entries[0] == "iwlwifi-cc-a0-60.ucode",
                "Single firmware entry must be parsed.");

        const fs::path empty_dir_path = root / "empty-dir.config";
        write_file(empty_dir_path,
                   "CONFIG_EXTRA_FIRMWARE=\"i915/tgl_dmc_ver2_12.bin\"\n"
                   "CONFIG_EXTRA_FIRMWARE_DIR=\"\"\n");
        const alfs::runner::ExtraFirmwareConfig empty_dir =
            alfs::runner::parse_extra_firmware_config(empty_dir_path);
        require(empty_dir.firmware_dir == "/lib/firmware",
                "Empty firmware directory must default to /lib/firmware.");

        const fs::path dedup_path = root / "dedup.config";
        write_file(dedup_path,
                   "CONFIG_EXTRA_FIRMWARE=\"i915/a.bin i915/a.bin i915/b.bin\"\n"
                   "CONFIG_EXTRA_FIRMWARE_DIR=\"/usr/lib/firmware\"\n");
        const alfs::runner::ExtraFirmwareConfig deduped =
            alfs::runner::parse_extra_firmware_config(dedup_path);
        require(deduped.firmware_dir == "/usr/lib/firmware",
                "Custom firmware directory must be preserved.");
        require(deduped.entries.size() == 2 &&
                    deduped.entries[0] == "i915/a.bin" &&
                    deduped.entries[1] == "i915/b.bin",
                "Duplicate entries must be deduplicated in order.");

        const fs::path unset_path = root / "unset.config";
        write_file(unset_path,
                   "# CONFIG_EXTRA_FIRMWARE is not set\n"
                   "CONFIG_SOMETHING_ELSE=y\n");
        const alfs::runner::ExtraFirmwareConfig unset =
            alfs::runner::parse_extra_firmware_config(unset_path);
        require(unset.entries.empty(),
                "Unset firmware entries must produce an empty list.");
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
            "../foo",
            "/etc/passwd",
            "a/../b",
            "a/./b",
            "a\\b",
            "a//b",
            "a/",
        };
        for (std::size_t index = 0; index < invalid_entries.size(); ++index)
        {
            const fs::path config_path =
                root / ("invalid-" + std::to_string(index) + ".config");
            write_file(config_path,
                       "CONFIG_EXTRA_FIRMWARE=\"" + invalid_entries[index] + "\"\n");
            bool rejected = false;
            try
            {
                (void)alfs::runner::parse_extra_firmware_config(config_path);
            }
            catch (const std::runtime_error &)
            {
                rejected = true;
            }
            require(rejected,
                    "Path-traversal firmware entries must be rejected.");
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
            (void)alfs::runner::resolve_firmware_destination(
                root, "/lib/firmware", "");
        }
        catch (const std::runtime_error &)
        {
            empty_rejected = true;
        }
        require(empty_rejected, "Empty firmware entries must be rejected.");

        bool dir_traversal_rejected = false;
        try
        {
            (void)alfs::runner::resolve_firmware_destination(
                root, "/../../etc", "passwd");
        }
        catch (const std::runtime_error &)
        {
            dir_traversal_rejected = true;
        }
        require(dir_traversal_rejected,
                "Firmware directories must not escape the rootfs either.");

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
                (void)alfs::runner::resolve_firmware_destination(
                    root, directory, "i915/blob.bin");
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
        require(intel.size() == 2, "Intel firmware must expose two candidates.");
        require(intel[0] == "https://raw.githubusercontent.com/intel/Intel-Linux-Processor-Microcode-Data-Files/main/intel-ucode/06-3f-02",
                "Intel firmware must prefer the GitHub raw mirror.");
        require(intel[1] == "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/intel-ucode/06-3f-02",
                "Intel firmware must fall back to kernel.org.");

        const std::vector<std::string> amd = alfs::runner::candidate_firmware_urls(
            "amd-ucode/microcode_amd_fam19h.bin");
        require(amd.size() == 2, "AMD firmware must expose two candidates.");
        require(amd[0] == "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/amd-ucode/microcode_amd_fam19h.bin",
                "AMD firmware must prefer kernel.org.");
        require(amd[1] == "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/amd-ucode/microcode_amd_fam19h.bin",
                "AMD firmware must fall back to GitLab.");

        const std::vector<std::string> i915 =
            alfs::runner::candidate_firmware_urls("i915/tgl_dmc_ver2_12.bin");
        require(i915.size() == 2, "i915 firmware must expose two candidates.");
        require(i915[0] == "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/i915/tgl_dmc_ver2_12.bin",
                "i915 firmware must prefer kernel.org.");
        require(i915[1] == "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/i915/tgl_dmc_ver2_12.bin",
                "i915 firmware must fall back to GitLab.");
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

        const fs::path destination =
            alfs::runner::resolve_firmware_destination(
                rootfs, "/lib/firmware", "i915/tgl_dmc_ver2_12.bin");
        require(destination == rootfs / "usr" / "lib" / "firmware" / "i915" /
                                      "tgl_dmc_ver2_12.bin",
                "Destination must map /lib/firmware into usr/lib/firmware.");

        alfs::runner::ExtraFirmwareConfig config;
        config.firmware_dir = "/lib/firmware";
        config.entries = {"i915/tgl_dmc_ver2_12.bin"};

        int downloader_calls = 0;
        alfs::runner::FirmwareStagingOptions options;
        options.rootfs_dir = rootfs;
        options.source_cache_dir = cache;
        options.downloader = [&](const std::string &url,
                                 const fs::path &part_path) -> bool
        {
            ++downloader_calls;
            if (url.starts_with("https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/"))
                return false;
            require(part_path.filename().string().find(".part-") !=
                        std::string::npos,
                    "Downloader must write to a temporary cache path.");
            require(!fs::exists(cache / "firmware" / "i915" /
                                "tgl_dmc_ver2_12.bin"),
                    "Cache destination must not appear before atomic rename.");
            write_file(part_path, "fallback-payload");
            return true;
        };

        alfs::runner::ensure_kernel_firmware(config, options);
        require(downloader_calls == 2,
                "Fallback must try the first URL then the second URL.");
        require(is_non_empty_file(cache / "firmware" / "i915" / "tgl_dmc_ver2_12.bin"),
                "Fallback download must populate the firmware cache.");
        require(read_file(cache / "firmware" / "i915" / "tgl_dmc_ver2_12.bin") ==
                    "fallback-payload",
                "Cache must contain the fallback payload.");
        require(is_non_empty_file(rootfs / "usr" / "lib" / "firmware" / "i915" /
                                  "tgl_dmc_ver2_12.bin"),
                "Blob must be staged into usr/lib/firmware.");
        require(read_file(rootfs / "usr" / "lib" / "firmware" / "i915" /
                          "tgl_dmc_ver2_12.bin") == "fallback-payload",
                "Staged blob must match the cache payload.");
        const fs::perms staged_mode = fs::status(destination).permissions();
        require((staged_mode & fs::perms::mask) ==
                    (fs::perms::owner_read | fs::perms::owner_write |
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
        require(downloader_calls == 0,
                "Already staged blobs must skip the downloader.");

        fs::remove(rootfs / "usr" / "lib" / "firmware" / "i915" / "tgl_dmc_ver2_12.bin");
        downloader_calls = 0;
        alfs::runner::ensure_kernel_firmware(config, options);
        require(downloader_calls == 0,
                "Cache hits must not invoke the downloader.");
        require(is_non_empty_file(rootfs / "usr" / "lib" / "firmware" / "i915" /
                                  "tgl_dmc_ver2_12.bin"),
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
        dry_options.downloader = [&](const std::string &,
                                     const fs::path &) -> bool
        {
            ++downloader_calls;
            return true;
        };
        alfs::runner::ensure_kernel_firmware(config, dry_options);
        require(downloader_calls == 0, "Dry runs must not download firmware.");
        require(!fs::exists(cache / "firmware" / "intel-ucode" / "06-3f-02"),
                "Dry runs must not write cache entries.");
        require(!fs::exists(rootfs / "lib" / "firmware" / "intel-ucode" / "06-3f-02"),
                "Dry runs must not stage firmware blobs.");

        alfs::runner::FirmwareStagingOptions zero_options;
        zero_options.rootfs_dir = rootfs;
        zero_options.source_cache_dir = cache;
        zero_options.downloader = [](const std::string &,
                                     const fs::path &part_path) -> bool
        {
            write_file(part_path, "");
            return true;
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
            require(message.find("https://raw.githubusercontent.com/intel/Intel-Linux-Processor-Microcode-Data-Files/main/intel-ucode/06-3f-02") !=
                        std::string::npos,
                    "Failure message must list attempted URLs.");
            require(message.find("CONFIG_EXTRA_FIRMWARE") != std::string::npos,
                    "Failure message must hint at clearing CONFIG_EXTRA_FIRMWARE.");
        }
        require(zero_rejected, "Zero-byte downloads must be refused.");
        require(!fs::exists(cache / "firmware" / "intel-ucode" / "06-3f-02"),
                "Zero-byte downloads must not populate the cache.");

        alfs::runner::FirmwareStagingOptions failing_options;
        failing_options.rootfs_dir = rootfs;
        failing_options.source_cache_dir = cache;
        failing_options.downloader = [](const std::string &,
                                        const fs::path &) -> bool
        {
            return false;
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
            require(message.find("https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/intel-ucode/06-3f-02") !=
                        std::string::npos,
                    "Failure message must list attempted URLs.");
        }
        require(failed, "Total download failure must throw.");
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
        options.downloader = [&](const std::string &url,
                                 const fs::path &part_path) -> bool
        {
            ++calls;
            downloaded_path = part_path;
            require(part_path.parent_path() == fs::temp_directory_path(),
                    "Uncached transfers must stay outside the rootfs.");
            require(part_path.filename().string().find(".part-") !=
                        std::string::npos,
                    "Uncached transfers must write a temporary sibling.");
            if (calls == 1)
            {
                require(url.starts_with("https://git.kernel.org/"),
                        "Uncached fetch must try kernel.org first.");
                write_file(part_path, "");
                return true;
            }
            require(url.starts_with("https://gitlab.com/kernel-firmware/"),
                    "Uncached fetch must fall back to GitLab.");
            write_file(part_path, "uncached-payload");
            return true;
        };
        alfs::runner::ensure_kernel_firmware(config, options);
        require(calls == 2, "Zero-byte first candidate must trigger fallback.");
        const fs::path destination = rootfs / "lib" / "firmware" /
                                     "amd-ucode" / "microcode_amd_fam19h.bin";
        require(read_file(destination) == "uncached-payload",
                "Uncached fallback must stage the second candidate.");
        require(!fs::exists(downloaded_path),
                "Successful uncached staging must remove the host temporary blob.");
        for (const auto &entry : fs::recursive_directory_iterator(rootfs))
            require(entry.path().filename().string().find(".part-") ==
                        std::string::npos,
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
        options.downloader = [&](const std::string &,
                                 const fs::path &part_path) -> bool
        {
            ++calls;
            download_paths.push_back(part_path);
            require(part_path.parent_path() == fs::temp_directory_path(),
                    "Failed uncached fetch must download outside the rootfs.");
            write_file(part_path, "partial-download");
            return false;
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
        require(calls == 2, "Both upstream URLs must be attempted.");
        require(download_paths.size() == 2,
                "Both failed candidates must use host temporary files.");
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
            (void)alfs::runner::resolve_firmware_destination(
                rootfs, "/lib/firmware", "i915/tgl_dmc_ver2_12.bin");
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
            (void)alfs::runner::resolve_firmware_destination(
                rootfs, "/lib/firmware", "i915/tgl_dmc_ver2_12.bin");
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        require(rejected,
                "Nested firmware symlinks escaping the rootfs must be rejected.");
    }
} // namespace

/// @brief Verifies kernel firmware parsing, URL resolution, caching, and staging.
///
/// @return Zero when every firmware scenario passes.
/// @throws std::runtime_error If a fixture or assertion fails unexpectedly.
int main()
{
    const TemporaryDirectory temporary;
    const fs::path &root = temporary.path;

    test_parse_config(root / "parse");
    test_reject_traversal(root / "traversal");
    test_candidate_urls();
    test_cache_and_staging(root / "staging");
    test_dry_run_and_failures(root / "failures");
    test_uncached_fallback(root / "uncached");
    test_uncached_failure_leaves_rootfs_empty(root / "uncached-failure");
    test_symlink_escape(root / "escape");

    std::cout << "Kernel firmware test passed!\n";
    return 0;
}
