#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Processors the build may use.
struct CpuResources
{
    /// @brief Online processors of the machine.
    unsigned online = 0;
    /// @brief Processors this process may run on (affinity mask and cgroup quota).
    unsigned usable = 0;
    /// @brief Processors the cgroup `cpu.max` quota allows, when it sets one.
    std::optional<double> cgroup_limit;
};

/// @brief Memory state of the host, in KiB.
struct MemoryStatus
{
    std::int64_t total_kb = 0;
    /// @brief `MemAvailable`: memory that can be used without swapping.
    std::int64_t available_kb = 0;
    std::int64_t swap_total_kb = 0;
    std::int64_t swap_free_kb = 0;
    /// @brief `memory.max` of this process's cgroup, when it sets one.
    std::optional<std::int64_t> cgroup_limit_kb;
    /// @brief `memory.current` of this process's cgroup, when known.
    std::optional<std::int64_t> cgroup_used_kb;
    /// @brief Whether a compressed RAM swap device (zram) is active.
    bool zram = false;

    /// @brief Memory a new process may use: `MemAvailable`, or less when the cgroup limit is
    ///        closer.
    /// @return Usable memory in KiB, never negative.
    /// @throws None.
    [[nodiscard]] std::int64_t usable_kb() const;
};

/// @brief What kind of device holds a directory.
enum class StorageKind : std::uint8_t
{
    /// @brief tmpfs or ramfs: memory.
    Ram,
    /// @brief Non-rotating local disk (SSD, NVMe).
    Ssd,
    /// @brief Rotating local disk.
    Hdd,
    /// @brief A disk attached over USB (stick, external drive, card reader).
    Usb,
    /// @brief NFS, CIFS, SSHFS, or another network file system.
    Network,
    /// @brief Device-mapper, overlay, or a device whose kind cannot be read.
    Unknown
};

/// @brief One line of `/proc/self/mountinfo`.
struct MountEntry
{
    std::string mount_point;
    std::string filesystem;
    /// @brief Mount source, such as `/dev/sdb1` or `tmpfs`.
    std::string source;
    /// @brief Per-mount and super-block options, comma-separated.
    std::string options;
    unsigned major = 0;
    unsigned minor = 0;
};

/// @brief What the host offers for one directory: device kind, file system, and space.
struct StorageInfo
{
    /// @brief The directory asked about.
    std::filesystem::path path;
    /// @brief The deepest existing directory of @c path, which was examined.
    std::filesystem::path probed;
    MountEntry mount;
    StorageKind kind = StorageKind::Unknown;
    /// @brief Block device name, such as `sdb`, when the mount has one.
    std::string device;
    bool removable = false;
    std::int64_t free_mb = 0;
    std::int64_t total_mb = 0;
    /// @brief Problems for building an LFS system there (file system, mount options).
    std::vector<std::string> warnings;
};

/// @brief Parses `/proc/meminfo`.
/// @param text File content.
/// @return Total, available, and swap memory; the cgroup fields stay empty.
/// @throws None.
[[nodiscard]] MemoryStatus parse_meminfo(std::string_view text);

/// @brief Parses a cgroup v2 `cpu.max` file (`max 100000` or `200000 100000`).
/// @param text File content.
/// @return Processors the quota allows, or no value without a quota.
/// @throws None.
[[nodiscard]] std::optional<double> parse_cgroup_cpu_max(std::string_view text);

/// @brief Parses a cgroup v2 byte count such as `memory.max` or `memory.current`.
/// @param text File content: a number of bytes or `max`.
/// @return KiB, or no value for `max` or unreadable content.
/// @throws None.
[[nodiscard]] std::optional<std::int64_t> parse_cgroup_bytes(std::string_view text);

/// @brief Finds the cgroup v2 directory of this process in `/proc/self/cgroup`.
/// @param text File content.
/// @return The path relative to the cgroup mount (`/user.slice/...`), or empty.
/// @throws None.
[[nodiscard]] std::string parse_cgroup_path(std::string_view text);

/// @brief Finds the mount holding a path in `/proc/self/mountinfo` content.
/// @param mountinfo File content.
/// @param path Absolute, canonical path.
/// @return The mount with the longest mount point containing @p path, or no value.
/// @throws None.
[[nodiscard]] std::optional<MountEntry> find_mount(std::string_view mountinfo,
                                                   const std::filesystem::path &path);

/// @brief Decides the kind of storage of a mount.
/// @param mount The mount.
/// @param device_sysfs Resolved `/sys/dev/block/MAJ:MIN` path, or empty without a block device.
/// @param rotational Content of the disk's `queue/rotational`, when readable.
/// @return The storage kind.
/// @throws None.
[[nodiscard]] StorageKind classify_storage(const MountEntry &mount, std::string_view device_sysfs,
                                           std::optional<bool> rotational);

/// @brief Lists why a mount is a poor place for building an LFS system.
/// @param mount The mount.
/// @return Warnings: a file system without POSIX owners and modes, `noexec`, `nodev`, read-only.
/// @throws None.
[[nodiscard]] std::vector<std::string> storage_warnings(const MountEntry &mount);

/// @brief Names a storage kind for reports.
/// @param kind Storage kind.
/// @return "RAM", "SSD", "HDD", "USB", "network", or "unknown".
/// @throws None.
[[nodiscard]] std::string_view storage_kind_name(StorageKind kind);

/// @brief Reads the processors this process may use.
/// @return Online and usable processors and the cgroup quota.
/// @throws None.
[[nodiscard]] CpuResources probe_cpu();

/// @brief Reads the current memory state, with the cgroup limit and zram swap.
/// @return Memory state; zero fields when `/proc/meminfo` cannot be read.
/// @throws None.
[[nodiscard]] MemoryStatus probe_memory();

/// @brief Examines the device and file system holding a directory.
/// @param path Directory; when it does not exist yet, its deepest existing parent is examined.
/// @return Storage description; @c kind is Unknown when the mount cannot be found.
/// @throws None.
[[nodiscard]] StorageInfo probe_storage(const std::filesystem::path &path);

/// @brief Formats processors, memory, and storage for `doctor`.
/// @param cpu Processors.
/// @param memory Memory state.
/// @param storage Examined directories.
/// @return Multi-line report ending in a newline.
/// @throws None.
[[nodiscard]] std::string format_host_resources(const CpuResources &cpu, const MemoryStatus &memory,
                                                const std::vector<StorageInfo> &storage);

/// @brief Inputs of the parallel job choice of one package.
struct JobInputs
{
    /// @brief Upper limit: the configured job count.
    int max_jobs = 1;
    /// @brief Processors the build may use.
    unsigned usable_cpus = 1;
    /// @brief Memory usable now, in KiB.
    std::int64_t available_kb = 0;
    /// @brief Memory kept free for the host and the rest of the build, in KiB.
    std::int64_t reserve_kb = 0;
    /// @brief Expected memory of one compiler job, in KiB.
    std::int64_t per_job_kb = 0;
};

/// @brief Parallel job count chosen for one package.
struct JobDecision
{
    int jobs = 1;
    /// @brief Whether memory, not processors or the configured count, set the limit.
    bool memory_limited = false;
};

/// @brief Chooses how many compiler jobs a package may run so that memory does not run out.
///
/// @details `min(max_jobs, usable_cpus, (available − reserve) / per_job)`, at least 1.
///
/// @param inputs Limits and memory figures.
/// @return Job count and what limited it.
/// @throws None.
[[nodiscard]] JobDecision choose_package_jobs(const JobInputs &inputs);

/// @brief Estimates the memory of one compiler job of a package.
///
/// @details The largest process measured in an earlier build of the package wins (a compiler
/// job is one such process). Without a measurement, a package needing more than 2 GB of
/// disk (LLVM, Qt, WebKitGTK, Firefox, ...) is taken as heavy C++ at 2 GiB per job;
/// anything else as 512 MiB.
///
/// @param previous_peak_kb Largest process of an earlier build, in KiB, or 0.
/// @param estimated_disk_mb Disk space the book gives for the package, or 0.
/// @return Memory per job in KiB.
/// @throws None.
[[nodiscard]] std::int64_t estimate_job_memory_kb(std::int64_t previous_peak_kb,
                                                  double estimated_disk_mb);
} // namespace alfs::runner
