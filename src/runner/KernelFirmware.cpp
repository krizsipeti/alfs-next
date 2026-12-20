#include "alfs/runner/KernelFirmware.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Default in-chroot firmware directory used when the config omits it.
constexpr std::string_view kDefaultFirmwareDir = "/lib/firmware";
/// @brief Number of seconds a download may spend establishing a connection.
constexpr long kConnectTimeoutSeconds = 30;
/// @brief Intel's official microcode repository (raw file endpoint; the release tag follows).
constexpr std::string_view kIntelMicrocodeRaw =
    "https://raw.githubusercontent.com/intel/Intel-Linux-Processor-Microcode-Data-Files/";
/// @brief Official linux-firmware git raw file endpoint.
constexpr std::string_view kKernelFirmwareRaw =
    "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/";
/// @brief Official linux-firmware GitLab raw file endpoint (the release tag follows).
constexpr std::string_view kGitLabFirmwareRaw =
    "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/";

/// @brief Validates one firmware blob path strictly against traversal and malformed input.
///
/// Rejects empty entries, leading `/`, backslashes, NUL bytes, empty path
/// components, and `.` or `..` components.
///
/// @param entry Candidate blob path relative to the firmware directory.
/// @return None.
/// @throws std::runtime_error If the entry is empty or unsafe.
void validate_firmware_entry(std::string_view entry)
{
    if (entry.empty())
        throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry: entry is empty.");
    if (entry.front() == '/')
        throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry '" + std::string(entry) +
                                 "': absolute paths are not allowed.");
    if (entry.find('\\') != std::string_view::npos)
        throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry '" + std::string(entry) +
                                 "': backslashes are not allowed.");
    if (entry.find('\0') != std::string_view::npos)
        throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry: NUL bytes are not allowed.");

    std::size_t component_start = 0;
    while (component_start <= entry.size())
    {
        const std::size_t slash = entry.find('/', component_start);
        const std::size_t component_end = slash == std::string_view::npos ? entry.size() : slash;
        const std::string_view component =
            entry.substr(component_start, component_end - component_start);
        if (component.empty())
            throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry '" + std::string(entry) +
                                     "': empty path components are not allowed.");
        if (component == "." || component == "..")
            throw std::runtime_error("Invalid CONFIG_EXTRA_FIRMWARE entry '" + std::string(entry) +
                                     "': '.' and '..' path components are not allowed.");
        if (slash == std::string_view::npos)
            break;
        component_start = slash + 1;
    }
}

/// @brief Trims leading and trailing ASCII whitespace from a string view.
///
/// @param value Input string view.
/// @return View of the trimmed substring.
/// @throws None.
std::string_view trim_whitespace(std::string_view value)
{
    std::size_t first = 0;
    while (first < value.size() &&
           (value[first] == ' ' || value[first] == '\t' || value[first] == '\r'))
        ++first;
    std::size_t last = value.size();
    while (last > first &&
           (value[last - 1] == ' ' || value[last - 1] == '\t' || value[last - 1] == '\r'))
        --last;
    return value.substr(first, last - first);
}

/// @brief Strips one pair of surrounding double quotes from a config value.
///
/// @param value Raw config value with surrounding whitespace already trimmed.
/// @return Unquoted value, or the input unchanged when not quoted.
/// @throws None.
std::string unquote_config_value(std::string_view value)
{
    const std::string_view trimmed = trim_whitespace(value);
    if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"')
        return std::string(trimmed.substr(1, trimmed.size() - 2));
    return std::string(trimmed);
}

/// @brief Checks whether a candidate path lies under a base directory.
///
/// @param base Base directory path.
/// @param candidate Candidate path to test.
/// @return True when candidate equals base or lies beneath it.
/// @throws None.
bool is_path_under(const std::filesystem::path &base, const std::filesystem::path &candidate)
{
    const std::filesystem::path relative = candidate.lexically_relative(base);
    if (relative.empty())
        return false;
    if (relative == ".")
        return true;
    const auto first = relative.begin();
    return first != relative.end() && *first != "..";
}

/// @brief Generates a process- and thread-unique temporary path beside a destination.
///
/// @param destination Final file path that will be replaced atomically.
/// @return Unique temporary path on the destination filesystem.
/// @throws None.
std::filesystem::path unique_temporary_path(const std::filesystem::path &destination)
{
    static std::atomic_size_t sequence{0};
    return destination.string() + ".part-" + std::to_string(static_cast<long long>(getpid())) +
           "-" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

/// @brief Removes a file when it exists, ignoring a missing entry.
///
/// @param path File to delete.
/// @return True when the file no longer exists after the call.
/// @throws None.
bool remove_if_present(const std::filesystem::path &path)
{
    std::error_code error;
    std::filesystem::remove(path, error);
    return !error;
}

/// @brief Removes a host-side temporary firmware download on scope exit.
struct TemporaryFirmwareFile
{
    /// @brief Host path to the downloaded blob awaiting staging.
    std::filesystem::path path;

    /// @brief Retains the temporary path for automatic cleanup.
    ///
    /// @param temporary_path Path outside the rootfs used for downloading.
    /// @throws None.
    explicit TemporaryFirmwareFile(std::filesystem::path temporary_path)
        : path(std::move(temporary_path))
    {
    }

    TemporaryFirmwareFile(const TemporaryFirmwareFile &) = delete;
    TemporaryFirmwareFile &operator=(const TemporaryFirmwareFile &) = delete;
    TemporaryFirmwareFile(TemporaryFirmwareFile &&) = delete;
    TemporaryFirmwareFile &operator=(TemporaryFirmwareFile &&) = delete;

    /// @brief Deletes the temporary blob, including when staging throws.
    ///
    /// @throws None.
    ~TemporaryFirmwareFile() { remove_if_present(path); }
};

/// @brief A private (mode 0700) temporary directory, removed with its contents on scope exit.
struct PrivateTemporaryDirectory
{
    /// @brief Directory created by mkdtemp below the host temporary directory.
    std::filesystem::path path;

    /// @brief Creates the directory.
    /// @throws std::runtime_error If it cannot be created.
    PrivateTemporaryDirectory()
    {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "alfs-kernel-firmware-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr)
            throw std::runtime_error("Unable to create a temporary firmware directory: " +
                                     core::errno_text(errno));
        path = pattern;
    }
    PrivateTemporaryDirectory(const PrivateTemporaryDirectory &) = delete;
    PrivateTemporaryDirectory &operator=(const PrivateTemporaryDirectory &) = delete;
    PrivateTemporaryDirectory(PrivateTemporaryDirectory &&) = delete;
    PrivateTemporaryDirectory &operator=(PrivateTemporaryDirectory &&) = delete;

    /// @brief Removes the directory and what is left in it.
    /// @throws None.
    ~PrivateTemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

/// @brief Copies a file through a temporary path and atomically renames it into place.
///
/// @param source Existing file to copy.
/// @param destination Final file path to replace.
/// @return True when the copy and atomic rename both succeeded.
/// @throws None.
bool copy_atomically(const std::filesystem::path &source, const std::filesystem::path &destination)
{
    const std::filesystem::path temporary_path = unique_temporary_path(destination);
    std::error_code error;
    std::filesystem::copy_file(source, temporary_path, error);
    if (error)
    {
        remove_if_present(temporary_path);
        return false;
    }

    error.clear();
    std::filesystem::rename(temporary_path, destination, error);
    if (error)
    {
        remove_if_present(temporary_path);
        return false;
    }
    return true;
}

/// @brief Checks whether `rootfs_dir / "lib"` is a symlink to `usr/lib`.
///
/// @param rootfs_dir Target root filesystem directory.
/// @return True when the symlink target is `usr/lib` or `/usr/lib`.
/// @throws None.
bool lib_symlink_targets_usr_lib(const std::filesystem::path &rootfs_dir)
{
    const std::filesystem::path lib_link = rootfs_dir / "lib";
    std::error_code error;
    if (!std::filesystem::is_symlink(lib_link, error) || error)
        return false;

    error.clear();
    const std::filesystem::path target = std::filesystem::read_symlink(lib_link, error);
    if (error)
        return false;

    std::string target_text = target.generic_string();
    while (target_text.size() > 1 && target_text.back() == '/')
        target_text.pop_back();
    return target_text == "usr/lib" || target_text == "/usr/lib";
}

/// @brief Verifies that no existing symlink component of a destination escapes the rootfs.
///
/// Walks every existing prefix of the destination below `rootfs_dir` and
/// resolves symlinks to their canonical targets, rejecting any target that
/// falls outside the canonical rootfs directory.
///
/// @param rootfs_dir Target root filesystem directory.
/// @param destination Resolved host destination path.
/// @return None.
/// @throws std::runtime_error If a symlink escapes the rootfs or cannot be resolved.
void verify_no_symlink_escape(const std::filesystem::path &rootfs_dir,
                              const std::filesystem::path &destination)
{
    std::error_code error;
    std::filesystem::path canonical_rootfs;
    if (std::filesystem::exists(rootfs_dir, error) && !error)
    {
        canonical_rootfs = std::filesystem::canonical(rootfs_dir, error);
        if (error)
            canonical_rootfs = std::filesystem::absolute(rootfs_dir).lexically_normal();
    }
    else
    {
        canonical_rootfs = std::filesystem::absolute(rootfs_dir).lexically_normal();
    }

    const std::filesystem::path relative = destination.lexically_relative(rootfs_dir);
    if (relative.empty() || relative == ".")
        return;

    std::filesystem::path current = rootfs_dir;
    for (const std::filesystem::path &component : relative)
    {
        current /= component;
        std::error_code status_error;
        const std::filesystem::file_status status =
            std::filesystem::symlink_status(current, status_error);
        // Only a missing component is fine (it is created below the checked
        // prefix); any other error means the path cannot be checked.
        if (status.type() == std::filesystem::file_type::not_found)
            continue;
        if (status_error)
            throw std::runtime_error("Unable to check firmware destination " + current.string() +
                                     ": " + status_error.message());
        if (!std::filesystem::is_symlink(status))
            continue;

        std::error_code canonical_error;
        const std::filesystem::path resolved = std::filesystem::canonical(current, canonical_error);
        if (canonical_error)
            throw std::runtime_error("Firmware destination contains an unresolvable symlink: " +
                                     current.string());

        if (!is_path_under(canonical_rootfs, resolved))
            throw std::runtime_error("Firmware destination symlink escapes the rootfs: " +
                                     current.string() + " -> " + resolved.string());
    }
}

/// @brief Downloads a firmware candidate with libcurl.
///
/// @param url Candidate download URL.
/// @param part_path Temporary destination for the download.
/// @return True when the transfer succeeded.
/// @throws std::runtime_error If libcurl cannot be initialized.
bool download_firmware_url(const std::string &url, const std::filesystem::path &part_path)
{
    HttpDownloadOptions options;
    options.connect_timeout_seconds = kConnectTimeoutSeconds;
    options.retries = 2;
    return http_download(url, part_path, options).ok;
}

/// @brief Tries upstream firmware URLs and atomically installs the first non-empty download.
///
/// Creates the destination directory, downloads each candidate to a
/// temporary sibling, and removes failed or empty transfers. Only a
/// successful non-empty transfer is renamed into the destination.
///
/// @param urls Ordered upstream candidate URLs.
/// @param destination Final cache or rootfs file path.
/// @param downloader Optional injectable transfer callback.
/// @return True when one candidate was downloaded and installed.
/// @throws std::runtime_error If the destination directory cannot be created.
bool fetch_firmware_candidates(const std::vector<std::string> &urls,
                               const std::filesystem::path &destination,
                               const FirmwareDownloader &downloader)
{
    std::error_code directory_error;
    std::filesystem::create_directories(destination.parent_path(), directory_error);
    if (directory_error)
        throw std::runtime_error("Unable to create firmware directory " +
                                 destination.parent_path().string() + ": " +
                                 directory_error.message());

    for (const std::string &url : urls)
    {
        const std::filesystem::path temporary_path = unique_temporary_path(destination);
        bool downloaded = false;
        try
        {
            downloaded = downloader ? downloader(url, temporary_path)
                                    : download_firmware_url(url, temporary_path);
        }
        catch (const std::exception &)
        {
            downloaded = false;
        }

        std::error_code size_error;
        const auto downloaded_size = std::filesystem::file_size(temporary_path, size_error);
        if (!downloaded || size_error || downloaded_size == 0)
        {
            remove_if_present(temporary_path);
            continue;
        }

        std::error_code rename_error;
        std::filesystem::rename(temporary_path, destination, rename_error);
        if (rename_error)
        {
            remove_if_present(temporary_path);
            continue;
        }
        return true;
    }
    return false;
}

/// @brief Builds the failure message when every upstream candidate fails.
///
/// @param rel_path Firmware blob path that could not be fetched.
/// @param urls Attempted candidate URLs in order.
/// @return Human-readable error describing the blob, URLs, and recovery hint.
/// @throws None.
std::string firmware_fetch_failure_message(std::string_view rel_path,
                                           const std::vector<std::string> &urls)
{
    std::ostringstream message;
    message << "Unable to fetch firmware blob '" << rel_path << "' from any upstream URL (tried: ";
    for (std::size_t index = 0; index < urls.size(); ++index)
    {
        if (index > 0)
            message << ", ";
        message << urls[index];
    }
    message << "). If this blob is not redistributable, clear "
               "CONFIG_EXTRA_FIRMWARE in the kernel .config and rebuild.";
    return message.str();
}

/// @brief Sets a staged firmware blob to mode `0644`.
///
/// @param destination Staged blob path.
/// @return None.
/// @throws std::runtime_error If the permissions cannot be applied.
void set_firmware_mode(const std::filesystem::path &destination)
{
    std::error_code error;
    std::filesystem::permissions(
        destination,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
            std::filesystem::perms::group_read | std::filesystem::perms::others_read,
        std::filesystem::perm_options::replace, error);
    if (error)
        throw std::runtime_error("Unable to set mode 0644 on firmware blob " +
                                 destination.string() + ": " + error.message());
}

/// @brief Copies a cached firmware blob into the rootfs and logs the staging.
///
/// @param cache_path Verified cache entry to copy.
/// @param destination Host destination path in the rootfs.
/// @param rel_path Blob path used for the log line.
/// @return None.
/// @throws std::runtime_error If directories cannot be created or copying fails.
void stage_from_cache(const std::filesystem::path &cache_path,
                      const std::filesystem::path &destination, std::string_view rel_path)
{
    std::error_code directory_error;
    std::filesystem::create_directories(destination.parent_path(), directory_error);
    if (directory_error)
        throw std::runtime_error("Unable to create firmware directory " +
                                 destination.parent_path().string() + ": " +
                                 directory_error.message());

    if (!copy_atomically(cache_path, destination))
        throw std::runtime_error("Unable to stage firmware blob '" + std::string(rel_path) +
                                 "' from " + cache_path.string() + " to " + destination.string() +
                                 ".");

    set_firmware_mode(destination);
    std::cout << "[FIRMWARE] Staged " << rel_path << '\n' << std::flush;
}
} // namespace

/// @brief Parses `CONFIG_EXTRA_FIRMWARE` and `CONFIG_EXTRA_FIRMWARE_DIR` from a kernel `.config`.
///
/// @param config_path Path to the kernel `.config` file to parse.
/// @return Parsed firmware directory and validated blob entries.
/// @throws std::runtime_error If the file cannot be opened or an entry is invalid.
ExtraFirmwareConfig parse_extra_firmware_config(const std::filesystem::path &config_path)
{
    std::ifstream input(config_path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to open kernel .config for firmware parsing: " +
                                 config_path.string());

    std::string raw_firmware;
    bool has_firmware = false;
    std::string raw_firmware_dir;
    bool has_firmware_dir = false;

    std::string line;
    while (std::getline(input, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        const std::string_view trimmed_line = trim_whitespace(line);
        if (trimmed_line.empty() || trimmed_line.front() == '#')
            continue;
        if (!trimmed_line.starts_with("CONFIG_"))
            continue;

        const std::size_t equals = trimmed_line.find('=');
        if (equals == std::string_view::npos)
            continue;

        const std::string_view key = trim_whitespace(trimmed_line.substr(0, equals));
        const std::string_view value = trimmed_line.substr(equals + 1);

        if (key == "CONFIG_EXTRA_FIRMWARE")
        {
            raw_firmware = unquote_config_value(value);
            has_firmware = true;
        }
        else if (key == "CONFIG_EXTRA_FIRMWARE_DIR")
        {
            raw_firmware_dir = unquote_config_value(value);
            has_firmware_dir = true;
        }
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading kernel .config: " + config_path.string());

    ExtraFirmwareConfig result;
    if (has_firmware_dir && !trim_whitespace(raw_firmware_dir).empty())
        result.firmware_dir = trim_whitespace(raw_firmware_dir);
    else
        result.firmware_dir = std::string(kDefaultFirmwareDir);

    if (has_firmware)
    {
        std::istringstream tokens(raw_firmware);
        std::set<std::string> seen;
        std::string token;
        while (tokens >> token)
        {
            validate_firmware_entry(token);
            if (seen.insert(token).second)
                result.entries.push_back(token);
        }
    }

    return result;
}

/// @brief Resolves official upstream download candidates for one firmware blob.
///
/// @details Every URL names the release tag of @p firmware, so all of them
/// serve the same file: `intel-ucode/` files come from Intel's microcode
/// repository, the others from kernel.org and then its GitLab mirror.
///
/// @param rel_path Firmware blob path relative to the firmware directory.
/// @param firmware Release tags to fetch from.
/// @return Candidate URLs ordered by download priority.
/// @throws std::bad_alloc If the strings cannot be allocated.
std::vector<std::string> candidate_firmware_urls(std::string_view rel_path,
                                                 const core::FirmwareSettings &firmware)
{
    const std::string relative(rel_path);
    if (rel_path.starts_with("intel-ucode/"))
        return {std::string(kIntelMicrocodeRaw) + firmware.effective_intel_microcode_revision() +
                "/" + relative};
    const std::string revision = firmware.effective_revision();
    // cgit names a tag or branch with h=, a commit with id=.
    const bool commit =
        revision.size() == 40 &&
        std::ranges::all_of(revision, [](unsigned char ch) { return std::isxdigit(ch) != 0; });
    return {std::string(kKernelFirmwareRaw) + relative + (commit ? "?id=" : "?h=") + revision,
            std::string(kGitLabFirmwareRaw) + revision + "/" + relative};
}

/// @brief Resolves the host destination path for one firmware blob under the rootfs.
///
/// @param rootfs_dir Target root filesystem directory.
/// @param firmware_dir In-chroot firmware directory from the kernel config.
/// @param rel_path Firmware blob path relative to the firmware directory.
/// @return Host path where the blob must be staged.
/// @throws std::runtime_error If the entry is invalid or a symlink escapes the rootfs.
std::filesystem::path resolve_firmware_destination(const std::filesystem::path &rootfs_dir,
                                                   std::string_view firmware_dir,
                                                   std::string_view rel_path)
{
    validate_firmware_entry(rel_path);

    const std::string firmware_dir_text =
        firmware_dir.empty() ? std::string(kDefaultFirmwareDir) : std::string(firmware_dir);
    if (firmware_dir_text.find('\\') != std::string::npos ||
        firmware_dir_text.find('\0') != std::string::npos)
        throw std::runtime_error(
            "Invalid CONFIG_EXTRA_FIRMWARE_DIR: backslashes and NUL bytes are not allowed.");
    for (const std::filesystem::path &component : std::filesystem::path(firmware_dir_text))
    {
        if (component == "..")
            throw std::runtime_error(
                "Invalid CONFIG_EXTRA_FIRMWARE_DIR: '..' components are not allowed.");
    }

    std::filesystem::path base;
    const bool map_lib = lib_symlink_targets_usr_lib(rootfs_dir);
    if (map_lib && firmware_dir_text == "/lib/firmware")
    {
        base = rootfs_dir / "usr" / "lib" / "firmware";
    }
    else if (map_lib && firmware_dir_text.starts_with("/lib/firmware/"))
    {
        base = rootfs_dir / "usr" / "lib" / "firmware" /
               std::filesystem::path(firmware_dir_text.substr(14));
    }
    else if (map_lib && firmware_dir_text == "/lib")
    {
        base = rootfs_dir / "usr" / "lib";
    }
    else if (map_lib && firmware_dir_text.starts_with("/lib/"))
    {
        base = rootfs_dir / "usr" / "lib" / std::filesystem::path(firmware_dir_text.substr(5));
    }
    else
    {
        const std::filesystem::path firmware_path(firmware_dir_text);
        if (firmware_path.is_absolute())
            base = rootfs_dir / firmware_path.relative_path();
        else
            base = rootfs_dir / firmware_path;
    }

    const std::filesystem::path destination =
        (base / std::filesystem::path(rel_path)).lexically_normal();

    const std::filesystem::path relative = destination.lexically_relative(rootfs_dir);
    if (relative.empty())
        throw std::runtime_error("Firmware destination escapes the rootfs for '" +
                                 std::string(rel_path) + "'.");
    for (const std::filesystem::path &component : relative)
    {
        if (component == "..")
            throw std::runtime_error("Firmware destination escapes the rootfs for '" +
                                     std::string(rel_path) + "'.");
    }

    verify_no_symlink_escape(rootfs_dir, destination);
    return destination;
}

namespace
{
/// @brief Name of the digest list kept in each revision directory of the firmware cache.
constexpr std::string_view kFirmwareDigestFile = "SHA256SUMS";

/// @brief Tells whether a path is a regular file with content.
/// @param path Candidate file.
/// @return True for a non-empty regular file.
/// @throws None.
bool is_non_empty_file(const std::filesystem::path &path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        return false;
    const auto size = std::filesystem::file_size(path, error);
    return !error && size > 0;
}

/// @brief Returns the release tag a firmware file is fetched from.
/// @param entry Firmware path relative to the firmware directory.
/// @param firmware `[firmware]` settings.
/// @return The Intel microcode tag for `intel-ucode/`, otherwise the linux-firmware tag.
/// @throws std::bad_alloc If the string cannot be allocated.
std::string firmware_revision_for(std::string_view entry, const core::FirmwareSettings &firmware)
{
    return entry.starts_with("intel-ucode/") ? firmware.effective_intel_microcode_revision()
                                             : firmware.effective_revision();
}

/// @brief Reads a `SHA256SUMS` list (`<digest>  <path>` lines); malformed lines are skipped.
/// @param path List file; a missing file is an empty list.
/// @return Recorded digests by firmware path.
/// @throws std::bad_alloc If memory runs out.
std::map<std::string, std::string> load_firmware_digests(const std::filesystem::path &path)
{
    std::map<std::string, std::string> digests;
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line))
    {
        if (line.size() > 66 && line.compare(64, 2, "  ") == 0 &&
            core::is_sha256_hex(std::string_view(line).substr(0, 64)))
            digests.insert_or_assign(line.substr(66), line.substr(0, 64));
    }
    return digests;
}

/// @brief Replaces a `SHA256SUMS` list atomically.
/// @param path List file.
/// @param digests Digests by firmware path.
/// @throws std::runtime_error If the list cannot be written or renamed into place.
void save_firmware_digests(const std::filesystem::path &path,
                           const std::map<std::string, std::string> &digests)
{
    const std::filesystem::path temporary_path = unique_temporary_path(path);
    {
        std::ofstream output(temporary_path, std::ios::trunc);
        for (const auto &[entry, digest] : digests)
            output << digest << "  " << entry << '\n';
        output.close();
        if (!output)
        {
            remove_if_present(temporary_path);
            throw std::runtime_error("Unable to write firmware digests to " + path.string());
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary_path, path, error);
    if (error)
    {
        remove_if_present(temporary_path);
        throw std::runtime_error("Unable to save firmware digests to " + path.string() + ": " +
                                 error.message());
    }
}

/// @brief Describes a firmware file whose SHA-256 differs from the expected one.
/// @param entry Firmware path.
/// @param revision Release tag it was fetched from.
/// @param actual Digest of the downloaded file.
/// @param expected Expected digest.
/// @param origin Where the expected digest comes from.
/// @return Error message with the way out.
/// @throws std::bad_alloc If the string cannot be allocated.
std::string firmware_digest_mismatch(std::string_view entry, std::string_view revision,
                                     std::string_view actual, std::string_view expected,
                                     std::string_view origin)
{
    return "Firmware '" + std::string(entry) + "' of release " + std::string(revision) +
           " has SHA-256 " + std::string(actual) + ", but " + std::string(expected) +
           " was expected (" + std::string(origin) +
           "). A release tag does not change, so the download is not the file it should be; "
           "check the network or the mirror, or pick another release in [firmware].";
}

/// @brief Formats the `--offline` refusal for one firmware blob.
/// @param entry Firmware path.
/// @param where Where a usable copy of the blob is missing.
/// @return Error message naming the blob and the way out.
/// @throws std::bad_alloc If the string cannot be allocated.
std::string offline_firmware_refusal(std::string_view entry, std::string_view where)
{
    return "--offline refuses this build: firmware blob '" + std::string(entry) + "' " +
           std::string(where) +
           ", and fetching it needs the network. Stage it into the source cache first, or drop "
           "--offline.";
}

/// @brief Fetches a firmware file into a temporary file, checks it, and stages it.
/// @details Used without a source cache: only a `[firmware.sha256]` digest can be checked.
/// @param entry Firmware path.
/// @param urls Candidate URLs.
/// @param destination Rootfs destination.
/// @param options Staging options.
/// @throws std::runtime_error If no URL works, the digest differs, staging fails, or
/// `options.offline` would need a download.
void stage_without_cache(const std::string &entry, const std::vector<std::string> &urls,
                         const std::filesystem::path &destination,
                         const FirmwareStagingOptions &options)
{
    const auto configured = options.firmware.sha256.find(entry);
    const bool has_configured = configured != options.firmware.sha256.end();
    if (is_non_empty_file(destination) &&
        (!has_configured || compute_file_sha256(destination) == configured->second))
        return;
    if (options.offline)
        throw std::runtime_error(
            offline_firmware_refusal(entry, "is neither staged in the rootfs nor cached"));
    // A private mkdtemp directory: a predictable name in /tmp could be a
    // link another user planted.
    const PrivateTemporaryDirectory temporary_directory;
    const TemporaryFirmwareFile temporary_file(temporary_directory.path / "firmware");
    if (!fetch_firmware_candidates(urls, temporary_file.path, options.downloader))
        throw std::runtime_error(firmware_fetch_failure_message(entry, urls));
    if (has_configured)
    {
        const std::string digest = compute_file_sha256(temporary_file.path);
        if (digest != configured->second)
            throw std::runtime_error(firmware_digest_mismatch(
                entry, firmware_revision_for(entry, options.firmware), digest, configured->second,
                "[firmware.sha256] in distro.toml"));
    }
    stage_from_cache(temporary_file.path, destination, entry);
}

/// @brief Makes sure the cache holds a verified copy of one firmware file.
/// @details The file lives in `<cache>/firmware/<release>/`, next to a
/// `SHA256SUMS` list. A `[firmware.sha256]` digest is checked first; otherwise
/// the digest recorded at the first download is. A cached copy that does not
/// match is fetched again; a download that does not match stops the build.
/// @param entry Firmware path.
/// @param urls Candidate URLs.
/// @param options Staging options with a source cache.
/// @return Cached file and its digest.
/// @throws std::runtime_error If no URL works, the digest differs, the list cannot be saved,
/// or `options.offline` would need a download.
std::pair<std::filesystem::path, std::string>
verified_cache_entry(const std::string &entry, const std::vector<std::string> &urls,
                     const FirmwareStagingOptions &options)
{
    const std::string revision = firmware_revision_for(entry, options.firmware);
    const std::filesystem::path revision_dir = options.source_cache_dir / "firmware" / revision;
    const std::filesystem::path cache_path = revision_dir / std::filesystem::path(entry);
    const std::filesystem::path digest_path = revision_dir / kFirmwareDigestFile;

    std::map<std::string, std::string> digests = load_firmware_digests(digest_path);
    const auto recorded = digests.find(entry);
    const auto configured = options.firmware.sha256.find(entry);
    std::optional<std::string> expected;
    std::string origin;
    if (configured != options.firmware.sha256.end())
    {
        expected = configured->second;
        origin = "[firmware.sha256] in distro.toml";
    }
    else if (recorded != digests.end())
    {
        expected = recorded->second;
        origin = "recorded at its first download in " + digest_path.string();
    }

    std::string digest;
    if (is_non_empty_file(cache_path))
    {
        digest = compute_file_sha256(cache_path);
        if (expected && digest != *expected)
        {
            if (options.offline)
                throw std::runtime_error(
                    offline_firmware_refusal(entry, "has no usable copy in the source cache"));
            std::cerr << "[FIRMWARE] Cached " << entry
                      << " does not match its SHA-256; downloading it again\n";
            remove_if_present(cache_path);
            digest.clear();
        }
    }
    if (digest.empty())
    {
        if (options.offline)
            throw std::runtime_error(
                offline_firmware_refusal(entry, "is missing from the source cache"));
        if (!fetch_firmware_candidates(urls, cache_path, options.downloader))
            throw std::runtime_error(firmware_fetch_failure_message(entry, urls));
        digest = compute_file_sha256(cache_path);
        if (expected && digest != *expected)
        {
            remove_if_present(cache_path);
            throw std::runtime_error(
                firmware_digest_mismatch(entry, revision, digest, *expected, origin));
        }
    }
    if (recorded == digests.end() || recorded->second != digest)
    {
        digests.insert_or_assign(entry, digest);
        save_firmware_digests(digest_path, digests);
    }
    return {cache_path, digest};
}
} // namespace

/// @brief Ensures every configured firmware blob is cached, verified, and staged into the rootfs.
///
/// @details Each file comes from the release tag of `[firmware]`. With a
/// source cache it is checked against `[firmware.sha256]` or the digest
/// recorded at its first download, and a staged copy that differs from it is
/// replaced; without a cache only `[firmware.sha256]` can be checked.
///
/// @param config Parsed firmware directory and blob entries.
/// @param options Rootfs, cache, release, dry-run, and downloader settings.
/// @return None.
/// @throws std::runtime_error If a blob cannot be fetched, verified, staged, or safely resolved.
void ensure_kernel_firmware(const ExtraFirmwareConfig &config,
                            const FirmwareStagingOptions &options)
{
    for (const std::string &entry : config.entries)
    {
        validate_firmware_entry(entry);
        const std::filesystem::path destination =
            resolve_firmware_destination(options.rootfs_dir, config.firmware_dir, entry);

        if (options.dry_run)
        {
            const std::string &configured = entry.starts_with("intel-ucode/")
                                                ? options.firmware.intel_microcode_revision
                                                : options.firmware.revision;
            std::cout << "[DRY-RUN FIRMWARE] Would ensure " << entry << " ("
                      << (configured.empty() ? std::string("newest release") : configured)
                      << ") -> " << destination.string() << '\n'
                      << std::flush;
            continue;
        }

        const std::vector<std::string> urls = candidate_firmware_urls(entry, options.firmware);
        if (options.source_cache_dir.empty())
        {
            stage_without_cache(entry, urls, destination, options);
            continue;
        }
        const auto [cache_path, digest] = verified_cache_entry(entry, urls, options);
        if (is_non_empty_file(destination) && compute_file_sha256(destination) == digest)
            continue;
        stage_from_cache(cache_path, destination, entry);
    }
}
} // namespace alfs::runner
