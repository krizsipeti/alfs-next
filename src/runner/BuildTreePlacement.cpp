#include "alfs/runner/BuildTreePlacement.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/Paths.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Formats kibibytes as whole mebibytes.
/// @param kb Size in KiB.
/// @return Text such as `1536 MiB`.
/// @throws None.
std::string mib(std::int64_t kb)
{
    return std::to_string(kb / 1024) + " MiB";
}

/// @brief Writes a whole buffer to a descriptor.
/// @param fd Open descriptor.
/// @param data Bytes to write.
/// @param size Number of bytes.
/// @return True when every byte was written.
/// @throws None.
bool write_all(int fd, const char *data, std::size_t size)
{
    while (size > 0)
    {
        const ssize_t written = ::write(fd, data, size);
        if (written <= 0)
            return false;
        data += written;
        size -= static_cast<std::size_t>(written);
    }
    return true;
}

/// @brief Writes and flushes the sequential part of the benchmark.
/// @param file File to create.
/// @param bytes Bytes to write.
/// @return True on success.
/// @throws None.
bool write_sequential(const std::filesystem::path &file, std::uint64_t bytes)
{
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const std::vector<char> block(std::size_t{1} << 20U, 'a');
    bool ok = true;
    for (std::uint64_t left = bytes; ok && left > 0;)
    {
        const std::size_t chunk =
            left < block.size() ? static_cast<std::size_t>(left) : block.size();
        ok = write_all(fd, block.data(), chunk);
        left -= chunk;
    }
    ok = ok && ::fdatasync(fd) == 0;
    return ::close(fd) == 0 && ok;
}

/// @brief Creates the small files of the benchmark and flushes the filesystem.
/// @param directory Directory to fill.
/// @param count Number of 4 KiB files.
/// @return True on success.
/// @throws None.
bool write_small_files(const std::filesystem::path &directory, unsigned count)
{
    const std::array<char, 4096> content{};
    for (unsigned index = 0; index < count; ++index)
    {
        const std::filesystem::path file = directory / ("f" + std::to_string(index));
        const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0)
            return false;
        const bool ok = write_all(fd, content.data(), content.size());
        if (::close(fd) != 0 || !ok)
            return false;
    }
    const int directory_fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0)
        return false;
    const bool synced = ::syncfs(directory_fd) == 0;
    return ::close(directory_fd) == 0 && synced;
}

/// @brief Seconds since a start time.
/// @param start Start time.
/// @return Elapsed seconds, at least one microsecond.
/// @throws None.
double seconds_since(std::chrono::steady_clock::time_point start)
{
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return seconds > 1e-6 ? seconds : 1e-6;
}
} // namespace

std::optional<BuildTreePlacement> parse_build_tree_placement(std::string_view name)
{
    if (name == "sources")
        return BuildTreePlacement::Sources;
    if (name == "auto")
        return BuildTreePlacement::Auto;
    if (name == "ram")
        return BuildTreePlacement::Ram;
    if (name == "disk")
        return BuildTreePlacement::Disk;
    return std::nullopt;
}

std::string_view build_tree_placement_name(BuildTreePlacement placement)
{
    switch (placement)
    {
    case BuildTreePlacement::Auto:
        return "auto";
    case BuildTreePlacement::Ram:
        return "ram";
    case BuildTreePlacement::Disk:
        return "disk";
    case BuildTreePlacement::Sources:
        break;
    }
    return "sources";
}

std::string_view build_tree_location_name(BuildTreeLocation location)
{
    switch (location)
    {
    case BuildTreeLocation::Ram:
        return "RAM";
    case BuildTreeLocation::Disk:
        return "fast disk";
    case BuildTreeLocation::Sources:
        break;
    }
    return "sources";
}

std::optional<StorageSpeed> measure_storage_speed(const std::filesystem::path &directory,
                                                  std::uint64_t sequential_bytes,
                                                  unsigned small_files)
{
    std::string pattern = (directory / "alfs-speed-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr)
        return std::nullopt;
    const std::filesystem::path scratch(pattern);
    const auto start = std::chrono::steady_clock::now();
    const bool sequential_ok = write_sequential(scratch / "sequential", sequential_bytes);
    const double sequential_seconds = seconds_since(start);
    const auto files_start = std::chrono::steady_clock::now();
    const bool files_ok = sequential_ok && write_small_files(scratch, small_files);
    const double files_seconds = seconds_since(files_start);
    std::error_code error;
    std::filesystem::remove_all(scratch, error);
    if (!files_ok)
        return std::nullopt;
    return StorageSpeed{.sequential_mib_s =
                            static_cast<double>(sequential_bytes) / 1048576.0 / sequential_seconds,
                        .files_per_second = small_files / files_seconds,
                        .seconds = sequential_seconds + files_seconds};
}

std::string format_storage_speed(const StorageSpeed &speed)
{
    std::array<char, 96> text{};
    const int written =
        std::snprintf(text.data(), text.size(), "%.0f MiB/s, %.0f files/s (%.2f s)",
                      speed.sequential_mib_s, speed.files_per_second, speed.seconds);
    return written < 0 ? std::string{} : std::string(text.data());
}

std::int64_t directory_size_kb(const std::filesystem::path &directory)
{
    std::uintmax_t bytes = 0;
    std::error_code error;
    std::filesystem::recursive_directory_iterator entries(
        directory, std::filesystem::directory_options::skip_permission_denied, error);
    for (; !error && entries != std::filesystem::recursive_directory_iterator();
         entries.increment(error))
    {
        std::error_code status_error;
        if (entries->is_regular_file(status_error) && !entries->is_symlink(status_error))
        {
            const std::uintmax_t size = entries->file_size(status_error);
            if (!status_error)
                bytes += size;
        }
    }
    return static_cast<std::int64_t>(bytes / 1024);
}

std::int64_t estimate_build_tree_kb(std::int64_t previous_tree_kb, double estimated_disk_mb)
{
    if (previous_tree_kb > 0)
        return previous_tree_kb + (previous_tree_kb / 10);
    if (estimated_disk_mb > 0.0)
        return static_cast<std::int64_t>(estimated_disk_mb * 1024.0);
    return std::int64_t{2} * 1024 * 1024;
}

namespace
{
/// @brief Tries RAM for a tree.
/// @param inputs Placement inputs.
/// @param needed_kb Tree size with margin.
/// @param problem Receives why RAM does not fit.
/// @return True when the tree fits in RAM.
/// @throws None.
bool ram_fits(const PlacementInputs &inputs, std::int64_t needed_kb, std::string &problem)
{
    if (!inputs.ram_free_kb)
    {
        problem = "no RAM filesystem";
        return false;
    }
    if (needed_kb > *inputs.ram_free_kb)
    {
        problem = "~" + mib(needed_kb) + " tree exceeds the " +
                  mib(inputs.ram_free_kb.value_or(0)) + " free in RAM";
        return false;
    }
    if (needed_kb + inputs.job_memory_kb + inputs.reserve_kb > inputs.available_kb)
    {
        problem = "~" + mib(needed_kb) + " tree and " + mib(inputs.job_memory_kb) +
                  " for jobs exceed the " + mib(inputs.available_kb - inputs.reserve_kb) +
                  " of memory left after the reserve";
        return false;
    }
    return true;
}

/// @brief Tries the fast disk for a tree.
/// @param inputs Placement inputs.
/// @param needed_kb Tree size with margin.
/// @param problem Receives why the fast disk is not used.
/// @return True when the tree goes to the fast disk.
/// @throws None.
bool disk_fits(const PlacementInputs &inputs, std::int64_t needed_kb, std::string &problem)
{
    if (!inputs.disk_free_kb)
    {
        problem = "no fast disk configured";
        return false;
    }
    if (needed_kb > *inputs.disk_free_kb)
    {
        problem = "~" + mib(needed_kb) + " tree exceeds the " +
                  mib(inputs.disk_free_kb.value_or(0)) + " free on the fast disk";
        return false;
    }
    if (inputs.placement == BuildTreePlacement::Auto && inputs.sources_speed && inputs.disk_speed &&
        inputs.disk_speed->seconds > 0.8 * inputs.sources_speed->seconds)
    {
        problem = "the fast disk is not measured faster than sources";
        return false;
    }
    return true;
}
} // namespace

PlacementDecision choose_build_tree_location(const PlacementInputs &inputs)
{
    if (inputs.placement == BuildTreePlacement::Sources)
        return {};
    if (inputs.pinned_to_sources)
        return {.location = BuildTreeLocation::Sources,
                .reason = "the build tree is kept, so it is built in sources"};
    const std::int64_t needed_kb = inputs.tree_kb + (inputs.tree_kb / 4);
    std::string reason;
    std::string problem;
    if (inputs.placement != BuildTreePlacement::Disk)
    {
        if (ram_fits(inputs, needed_kb, problem))
            return {.location = BuildTreeLocation::Ram,
                    .reason = "~" + mib(needed_kb) + " tree in RAM (" +
                              mib(inputs.ram_free_kb.value_or(0)) + " free)"};
        reason = problem;
    }
    if (inputs.placement != BuildTreePlacement::Ram)
    {
        if (disk_fits(inputs, needed_kb, problem))
            return {.location = BuildTreeLocation::Disk,
                    .reason = (reason.empty() ? "" : reason + "; ") + "~" + mib(needed_kb) +
                              " tree on the fast disk (" + mib(inputs.disk_free_kb.value_or(0)) +
                              " free)"};
        reason += (reason.empty() ? "" : "; ") + problem;
    }
    return {.location = BuildTreeLocation::Sources, .reason = reason + "; built in sources"};
}
std::string rootfs_tree_key(const std::filesystem::path &rootfs)
{
    std::error_code error;
    std::filesystem::path absolute = std::filesystem::absolute(rootfs, error);
    if (error)
        absolute = rootfs;
    const std::string text = core::normal_path(absolute).string();
    // FNV-1a: stable across runs and builds, unlike std::hash.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const char character : text)
    {
        hash ^= static_cast<unsigned char>(character);
        hash *= 0x100000001b3ULL;
    }
    std::array<char, 17> digits{};
    static_cast<void>(std::snprintf(digits.data(), digits.size(), "%016llx",
                                    static_cast<unsigned long long>(hash)));
    return "rootfs-" + std::string(digits.data());
}

std::filesystem::path ram_build_tree_directory(const std::filesystem::path &ram_tree_dir,
                                               const std::filesystem::path &rootfs)
{
    return ram_tree_dir / ("alfs-next-" + std::to_string(::geteuid())) / rootfs_tree_key(rootfs);
}

std::filesystem::path disk_build_tree_directory(const std::filesystem::path &build_tree_dir,
                                                const std::filesystem::path &rootfs)
{
    return build_tree_dir / "alfs-next-trees" / rootfs_tree_key(rootfs);
}

void ensure_private_directory(const std::filesystem::path &directory)
{
    if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::runtime_error("Unable to create build tree directory " + directory.string() +
                                 ": " + core::errno_text(errno));
    struct stat info{};
    if (::lstat(directory.c_str(), &info) != 0)
        throw std::runtime_error("Unable to inspect build tree directory " + directory.string() +
                                 ": " + core::errno_text(errno));
    if (!S_ISDIR(info.st_mode))
        throw std::runtime_error("Build tree directory " + directory.string() +
                                 " is not a directory (a symbolic link?); remove it first.");
    if (info.st_uid != ::geteuid())
        throw std::runtime_error("Build tree directory " + directory.string() +
                                 " belongs to another user; remove it first.");
    if ((info.st_mode & 077U) != 0 && ::chmod(directory.c_str(), 0700) != 0)
        throw std::runtime_error("Unable to make build tree directory " + directory.string() +
                                 " private: " + core::errno_text(errno));
}
} // namespace alfs::runner
