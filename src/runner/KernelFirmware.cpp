#include "alfs/runner/KernelFirmware.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "KernelFirmwareDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
/// @brief Default in-chroot firmware directory used when the config omits it.
constexpr std::string_view kDefaultFirmwareDir = "/lib/firmware";
/// @brief Intel's official microcode repository (raw file endpoint; the release tag follows).
constexpr std::string_view kIntelMicrocodeRaw =
    "https://raw.githubusercontent.com/intel/Intel-Linux-Processor-Microcode-Data-Files/";
/// @brief Official linux-firmware git raw file endpoint.
constexpr std::string_view kKernelFirmwareRaw =
    "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/";
/// @brief Official linux-firmware GitLab raw file endpoint (the release tag follows).
constexpr std::string_view kGitLabFirmwareRaw =
    "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/";

} // namespace

namespace detail
{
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
} // namespace detail

namespace
{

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

/// @brief Reads the `Link: <name> -> <target>` lines of a linux-firmware `WHENCE` list.
///
/// @param whence Contents of the `WHENCE` file.
/// @return Targets by link path.
/// @throws std::bad_alloc If memory runs out.
FirmwareLinks parse_firmware_links(std::string_view whence)
{
    constexpr std::string_view kLinkPrefix = "Link:";
    constexpr std::string_view kArrow = " -> ";
    const auto unquote = [](std::string_view value)
    {
        value = trim_whitespace(value);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        return std::string(value);
    };

    FirmwareLinks links;
    std::size_t line_start = 0;
    while (line_start < whence.size())
    {
        std::size_t line_end = whence.find('\n', line_start);
        if (line_end == std::string_view::npos)
            line_end = whence.size();
        const std::string_view line = whence.substr(line_start, line_end - line_start);
        line_start = line_end + 1;
        if (!line.starts_with(kLinkPrefix))
            continue;
        const std::string_view body = line.substr(kLinkPrefix.size());
        const std::size_t arrow = body.find(kArrow);
        if (arrow == std::string_view::npos)
            continue;
        std::string name = unquote(body.substr(0, arrow));
        std::string target = unquote(body.substr(arrow + kArrow.size()));
        if (!name.empty() && !target.empty())
            links.insert_or_assign(std::move(name), std::move(target));
    }
    return links;
}

/// @brief Follows `WHENCE` links from a firmware path to the file the repository holds.
///
/// @param rel_path Firmware path relative to the firmware directory.
/// @param links Links from parse_firmware_links().
/// @return The path of the file in the repository, or no value when no link applies.
/// @throws std::runtime_error If a target leads outside the firmware tree or the links loop.
std::optional<std::string> resolve_firmware_link(std::string_view rel_path,
                                                 const FirmwareLinks &links)
{
    // linux-firmware chains are short; a deeper one is a loop.
    constexpr int kMaxLinkHops = 16;
    std::string current(rel_path);
    bool followed = false;
    for (int hop = 0; hop < kMaxLinkHops; ++hop)
    {
        // The longest link that is the path itself or one of its directories.
        auto link = links.end();
        std::size_t prefix_size = current.size();
        while (true)
        {
            link = links.find(std::string_view(current).substr(0, prefix_size));
            if (link != links.end())
                break;
            const std::size_t slash = current.rfind('/', prefix_size - 1);
            if (slash == std::string::npos)
                break;
            prefix_size = slash;
        }
        if (link == links.end())
            return followed ? std::optional<std::string>(current) : std::nullopt;

        const std::string &target = link->second;
        if (target.front() == '/')
            throw std::runtime_error("WHENCE link '" + link->first + " -> " + target +
                                     "' has an absolute target.");
        std::string resolved = (std::filesystem::path(link->first).parent_path() / target /
                                std::filesystem::path(current.substr(prefix_size)).relative_path())
                                   .lexically_normal()
                                   .generic_string();
        while (!resolved.empty() && resolved.back() == '/')
            resolved.pop_back();
        if (resolved.empty() || resolved == "." || resolved == ".." || resolved.starts_with("../"))
            throw std::runtime_error("WHENCE link '" + link->first + " -> " + target +
                                     "' leads outside the firmware tree.");
        current = std::move(resolved);
        followed = true;
    }
    throw std::runtime_error("WHENCE links for '" + std::string(rel_path) +
                             "' form a loop or are nested more than " +
                             std::to_string(kMaxLinkHops) + " deep.");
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

} // namespace alfs::runner
