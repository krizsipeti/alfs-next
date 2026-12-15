#include "alfs/runner/HostResources.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <sched.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Reads a whole small file such as a `/proc` or `/sys` entry.
/// @param path File to read.
/// @return Content, or no value when the file cannot be read.
/// @throws None.
std::optional<std::string> read_text(const std::filesystem::path &path)
{
    std::ifstream input(path);
    if (!input)
        return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

/// @brief Parses a whole decimal number, ignoring surrounding white space.
/// @param text Text holding the number.
/// @return The number, or no value when @p text is not one.
/// @throws None.
std::optional<std::int64_t> parse_integer(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    std::int64_t value = 0;
    const char *begin = std::to_address(text.begin());
    const char *end = std::to_address(text.end());
    const auto parsed = std::from_chars(begin, end, value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end)
        return std::nullopt;
    return value;
}

/// @brief Splits text at one separator character.
/// @param text Text to split.
/// @param separator Separator.
/// @return The pieces, empty ones included.
/// @throws None.
std::vector<std::string_view> split(std::string_view text, char separator)
{
    std::vector<std::string_view> pieces;
    while (true)
    {
        const std::size_t position = text.find(separator);
        pieces.push_back(text.substr(0, position));
        if (position == std::string_view::npos)
            return pieces;
        text.remove_prefix(position + 1);
    }
}

/// @brief Decodes the octal escapes (`\040` for a space) of a mountinfo path.
/// @param text Escaped path.
/// @return Decoded path.
/// @throws None.
std::string unescape_mount_path(std::string_view text)
{
    std::string decoded;
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if (text[index] == '\\' && index + 3 < text.size())
        {
            unsigned value = 0;
            const auto parsed =
                std::from_chars(text.data() + index + 1, text.data() + index + 4, value, 8);
            if (parsed.ec == std::errc{} && parsed.ptr == text.data() + index + 4)
            {
                decoded.push_back(static_cast<char>(value));
                index += 3;
                continue;
            }
        }
        decoded.push_back(text[index]);
    }
    return decoded;
}

/// @brief Parses one line of `/proc/self/mountinfo`.
/// @param line The line.
/// @return The mount, or no value for a malformed line.
/// @throws None.
std::optional<MountEntry> parse_mount_line(std::string_view line)
{
    const std::size_t separator = line.find(" - ");
    if (separator == std::string_view::npos)
        return std::nullopt;
    const std::vector<std::string_view> head = split(line.substr(0, separator), ' ');
    const std::vector<std::string_view> tail = split(line.substr(separator + 3), ' ');
    if (head.size() < 6 || tail.size() < 3)
        return std::nullopt;
    const std::vector<std::string_view> device = split(head[2], ':');
    if (device.size() != 2)
        return std::nullopt;
    const auto major = parse_integer(device[0]);
    const auto minor = parse_integer(device[1]);
    if (!major || !minor)
        return std::nullopt;
    MountEntry entry;
    entry.mount_point = unescape_mount_path(head[4]);
    entry.filesystem = std::string(tail[0]);
    entry.source = unescape_mount_path(tail[1]);
    entry.options = std::string(head[5]) + "," + std::string(tail[2]);
    entry.major = static_cast<unsigned>(*major);
    entry.minor = static_cast<unsigned>(*minor);
    return entry;
}

/// @brief Tells whether a mount point contains a path, at a component boundary.
/// @param mount_point Mount point.
/// @param path Absolute path.
/// @return True when @p path is the mount point or lies below it.
/// @throws None.
bool mount_contains(std::string_view mount_point, std::string_view path)
{
    if (mount_point == "/")
        return true;
    return path.starts_with(mount_point) &&
           (path.size() == mount_point.size() || path[mount_point.size()] == '/');
}

/// @brief Tells whether a comma-separated option list holds an option.
/// @param options Option list.
/// @param option Option to look for.
/// @return True when present.
/// @throws None.
bool has_option(std::string_view options, std::string_view option)
{
    const std::vector<std::string_view> list = split(options, ',');
    return std::ranges::find(list, option) != list.end();
}

/// @brief Formats a KiB amount as MiB or GiB with one decimal.
/// @param kib Amount in KiB.
/// @return Text such as "512 MiB" or "15.5 GiB".
/// @throws None.
std::string format_kib(std::int64_t kib)
{
    constexpr double kKibPerGib = 1024.0 * 1024.0;
    std::ostringstream text;
    if (kib >= std::int64_t{1024} * 1024)
        text << std::fixed << std::setprecision(1) << static_cast<double>(kib) / kKibPerGib
             << " GiB";
    else
        text << kib / 1024 << " MiB";
    return text.str();
}

/// @brief Lists the cgroup directories of this process, deepest first.
/// @return Directories under `/sys/fs/cgroup`, or none without cgroup v2.
/// @throws None.
std::vector<std::filesystem::path> cgroup_directories()
{
    const auto text = read_text("/proc/self/cgroup");
    if (!text)
        return {};
    const std::string relative = parse_cgroup_path(*text);
    if (relative.empty())
        return {};
    std::vector<std::filesystem::path> directories;
    std::filesystem::path directory = std::filesystem::path("/sys/fs/cgroup") / relative.substr(1);
    while (true)
    {
        directories.push_back(directory);
        if (directory == "/sys/fs/cgroup" || !directory.has_parent_path())
            return directories;
        directory = directory.parent_path();
    }
}

/// @brief Finds the block device directory in sysfs for a mount.
/// @param mount The mount.
/// @return Resolved `/sys/devices/...` directory of the device, or empty.
/// @throws None.
std::filesystem::path device_sysfs_directory(const MountEntry &mount)
{
    unsigned major = mount.major;
    unsigned minor = mount.minor;
    struct stat source_status{};
    // btrfs and some other file systems report an anonymous device (major 0).
    if (major == 0 && mount.source.starts_with("/dev/") &&
        stat(mount.source.c_str(), &source_status) == 0 && S_ISBLK(source_status.st_mode))
    {
        major = ::major(source_status.st_rdev);
        minor = ::minor(source_status.st_rdev);
    }
    if (major == 0)
        return {};
    std::error_code error;
    const std::filesystem::path resolved = std::filesystem::canonical(
        "/sys/dev/block/" + std::to_string(major) + ":" + std::to_string(minor), error);
    return error ? std::filesystem::path{} : resolved;
}
} // namespace

std::int64_t MemoryStatus::usable_kb() const
{
    std::int64_t usable = available_kb;
    if (cgroup_limit_kb)
        usable = std::min(usable, *cgroup_limit_kb - cgroup_used_kb.value_or(0));
    return std::max<std::int64_t>(usable, 0);
}

MemoryStatus parse_meminfo(std::string_view text)
{
    MemoryStatus status;
    for (const std::string_view line : split(text, '\n'))
    {
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view value = line.substr(colon + 1);
        if (value.ends_with(" kB"))
            value.remove_suffix(3);
        const std::int64_t kib = parse_integer(value).value_or(0);
        const std::string_view key = line.substr(0, colon);
        if (key == "MemTotal")
            status.total_kb = kib;
        else if (key == "MemAvailable")
            status.available_kb = kib;
        else if (key == "SwapTotal")
            status.swap_total_kb = kib;
        else if (key == "SwapFree")
            status.swap_free_kb = kib;
    }
    return status;
}

std::optional<double> parse_cgroup_cpu_max(std::string_view text)
{
    const std::vector<std::string_view> fields = split(text.substr(0, text.find('\n')), ' ');
    if (fields.size() != 2)
        return std::nullopt;
    const auto quota = parse_integer(fields[0]);
    const auto period = parse_integer(fields[1]);
    if (!quota || !period || *quota <= 0 || *period <= 0)
        return std::nullopt;
    return static_cast<double>(*quota) / static_cast<double>(*period);
}

std::optional<std::int64_t> parse_cgroup_bytes(std::string_view text)
{
    const auto bytes = parse_integer(text);
    if (!bytes || *bytes < 0)
        return std::nullopt;
    return *bytes / 1024;
}

std::string parse_cgroup_path(std::string_view text)
{
    for (const std::string_view line : split(text, '\n'))
    {
        if (line.starts_with("0::/"))
            return std::string(line.substr(3));
    }
    return {};
}

std::optional<MountEntry> find_mount(std::string_view mountinfo, const std::filesystem::path &path)
{
    const std::string target = path.string();
    std::optional<MountEntry> best;
    for (const std::string_view line : split(mountinfo, '\n'))
    {
        std::optional<MountEntry> entry = parse_mount_line(line);
        // A later mount on the same point hides the earlier one, so ties go to the later line.
        if (entry && mount_contains(entry->mount_point, target) &&
            (!best || entry->mount_point.size() >= best->mount_point.size()))
            best = std::move(entry);
    }
    return best;
}

StorageKind classify_storage(const MountEntry &mount, std::string_view device_sysfs,
                             std::optional<bool> rotational)
{
    static constexpr std::array<std::string_view, 2> kRamFilesystems = {"tmpfs", "ramfs"};
    static constexpr std::array<std::string_view, 7> kNetworkFilesystems = {
        "nfs", "nfs4", "cifs", "smb3", "fuse.sshfs", "9p", "virtiofs"};
    if (std::ranges::find(kRamFilesystems, mount.filesystem) != kRamFilesystems.end())
        return StorageKind::Ram;
    if (std::ranges::find(kNetworkFilesystems, mount.filesystem) != kNetworkFilesystems.end())
        return StorageKind::Network;
    if (device_sysfs.find("/usb") != std::string_view::npos)
        return StorageKind::Usb;
    if (rotational)
        return *rotational ? StorageKind::Hdd : StorageKind::Ssd;
    return StorageKind::Unknown;
}

std::vector<std::string> storage_warnings(const MountEntry &mount)
{
    static constexpr std::array<std::string_view, 6> kNonPosix = {"vfat", "msdos", "exfat",
                                                                  "ntfs", "ntfs3", "fuseblk"};
    std::vector<std::string> warnings;
    if (std::ranges::find(kNonPosix, mount.filesystem) != kNonPosix.end())
        warnings.push_back(mount.filesystem +
                           " keeps no Unix owners and permissions; an LFS system cannot be "
                           "built on it");
    if (has_option(mount.options, "ro"))
        warnings.emplace_back("mounted read-only");
    if (has_option(mount.options, "noexec"))
        warnings.emplace_back("mounted noexec: programs built there cannot run");
    return warnings;
}

std::string_view storage_kind_name(StorageKind kind)
{
    switch (kind)
    {
    case StorageKind::Ram:
        return "RAM";
    case StorageKind::Ssd:
        return "SSD";
    case StorageKind::Hdd:
        return "HDD";
    case StorageKind::Usb:
        return "USB";
    case StorageKind::Network:
        return "network";
    default:
        return "unknown";
    }
}

CpuResources probe_cpu()
{
    CpuResources cpu;
    cpu.online = static_cast<unsigned>(std::max(1L, sysconf(_SC_NPROCESSORS_ONLN)));
    cpu_set_t mask;
    CPU_ZERO(&mask);
    cpu.usable = sched_getaffinity(0, sizeof(mask), &mask) == 0
                     ? static_cast<unsigned>(CPU_COUNT(&mask))
                     : cpu.online;
    for (const std::filesystem::path &directory : cgroup_directories())
    {
        const auto text = read_text(directory / "cpu.max");
        const auto limit = text ? parse_cgroup_cpu_max(*text) : std::nullopt;
        if (limit && (!cpu.cgroup_limit || *limit < *cpu.cgroup_limit))
            cpu.cgroup_limit = limit;
    }
    if (cpu.cgroup_limit)
        cpu.usable = std::min(cpu.usable, static_cast<unsigned>(std::ceil(*cpu.cgroup_limit)));
    cpu.usable = std::max(cpu.usable, 1U);
    return cpu;
}

MemoryStatus probe_memory()
{
    MemoryStatus memory = parse_meminfo(read_text("/proc/meminfo").value_or(""));
    // The tightest limit wins: an ancestor's limit also counts its other children.
    for (const std::filesystem::path &directory : cgroup_directories())
    {
        const auto limit_text = read_text(directory / "memory.max");
        const auto limit = limit_text ? parse_cgroup_bytes(*limit_text) : std::nullopt;
        if (!limit)
            continue;
        const auto used_text = read_text(directory / "memory.current");
        const std::int64_t used = used_text ? parse_cgroup_bytes(*used_text).value_or(0) : 0;
        if (!memory.cgroup_limit_kb ||
            *limit - used < *memory.cgroup_limit_kb - memory.cgroup_used_kb.value_or(0))
        {
            memory.cgroup_limit_kb = limit;
            memory.cgroup_used_kb = used;
        }
    }
    memory.zram = read_text("/proc/swaps").value_or("").find("/dev/zram") != std::string::npos;
    return memory;
}

StorageInfo probe_storage(const std::filesystem::path &path)
{
    StorageInfo info;
    info.path = path;
    std::error_code error;
    std::filesystem::path probed = std::filesystem::absolute(path, error);
    while (!probed.empty() && !std::filesystem::exists(probed, error) && probed.has_parent_path() &&
           probed != probed.parent_path())
        probed = probed.parent_path();
    info.probed = std::filesystem::weakly_canonical(probed, error);
    if (error)
        info.probed = probed;

    struct statvfs space{};
    if (statvfs(info.probed.c_str(), &space) == 0)
    {
        const auto block = static_cast<std::int64_t>(space.f_frsize);
        info.free_mb =
            static_cast<std::int64_t>(space.f_bavail) * block / (std::int64_t{1024} * 1024);
        info.total_mb =
            static_cast<std::int64_t>(space.f_blocks) * block / (std::int64_t{1024} * 1024);
    }
    const auto mount = find_mount(read_text("/proc/self/mountinfo").value_or(""), info.probed);
    if (!mount)
        return info;
    info.mount = *mount;
    info.warnings = storage_warnings(info.mount);

    std::filesystem::path device = device_sysfs_directory(info.mount);
    if (!device.empty() && std::filesystem::exists(device / "partition", error))
        device = device.parent_path();
    std::optional<bool> rotational;
    if (!device.empty())
    {
        info.device = device.filename().string();
        if (const auto value = read_text(device / "queue" / "rotational"))
            rotational = parse_integer(*value).value_or(0) != 0;
        info.removable = parse_integer(read_text(device / "removable").value_or("0")) == 1;
    }
    info.kind = classify_storage(info.mount, device.string(), rotational);
    return info;
}

std::string format_host_resources(const CpuResources &cpu, const MemoryStatus &memory,
                                  const std::vector<StorageInfo> &storage)
{
    std::ostringstream text;
    text << "Hardware\n  CPU      " << cpu.usable << " usable of " << cpu.online << " online";
    if (cpu.cgroup_limit)
        text << " (cgroup quota " << std::fixed << std::setprecision(1) << *cpu.cgroup_limit << ")";
    text << "\n  Memory   " << format_kib(memory.total_kb) << " total, "
         << format_kib(memory.usable_kb()) << " available";
    if (memory.cgroup_limit_kb)
        text << " (cgroup limit " << format_kib(*memory.cgroup_limit_kb) << ")";
    text << ", swap " << format_kib(memory.swap_total_kb) << (memory.zram ? " (zram)" : "") << '\n';
    for (const StorageInfo &info : storage)
    {
        text << "  " << info.path.string() << ": " << storage_kind_name(info.kind);
        if (!info.mount.filesystem.empty())
            text << ", " << info.mount.filesystem;
        if (!info.device.empty())
            text << " on " << info.device << (info.removable ? " (removable)" : "");
        text << ", " << format_kib(info.free_mb * 1024) << " free of "
             << format_kib(info.total_mb * 1024);
        if (info.probed != info.path)
            text << " (examined " << info.probed.string() << ")";
        text << '\n';
        for (const std::string &warning : info.warnings)
            text << "    ! " << warning << '\n';
    }
    return text.str();
}

JobDecision choose_package_jobs(const JobInputs &inputs)
{
    const int processors = static_cast<int>(std::max(inputs.usable_cpus, 1U));
    const int cap =
        std::max(1, inputs.max_jobs > 0 ? std::min(inputs.max_jobs, processors) : processors);
    if (inputs.per_job_kb <= 0)
        return {.jobs = cap, .memory_limited = false};
    const std::int64_t budget = inputs.available_kb - inputs.reserve_kb;
    const std::int64_t by_memory = budget > 0 ? budget / inputs.per_job_kb : 0;
    if (by_memory >= cap)
        return {.jobs = cap, .memory_limited = false};
    return {.jobs = static_cast<int>(std::max<std::int64_t>(by_memory, 1)), .memory_limited = true};
}

std::int64_t estimate_job_memory_kb(std::int64_t previous_peak_kb, double estimated_disk_mb)
{
    constexpr std::int64_t kLightJobKb = std::int64_t{512} * 1024;
    constexpr std::int64_t kHeavyJobKb = std::int64_t{2} * 1024 * 1024;
    constexpr double kHeavyDiskMb = 2000.0;
    if (previous_peak_kb > 0)
        return previous_peak_kb + (previous_peak_kb / 10);
    return estimated_disk_mb > kHeavyDiskMb ? kHeavyJobKb : kLightJobKb;
}
} // namespace alfs::runner
