#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief How the build chooses where a package's source tree is extracted and built.
enum class BuildTreePlacement : std::uint8_t
{
    /// @brief Always in the sources directory (the behaviour before placement existed).
    Sources,
    /// @brief In RAM when it fits, else on the fast disk when that is faster, else in sources.
    Auto,
    /// @brief In RAM when it fits, else in sources.
    Ram,
    /// @brief On the fast disk when it has room, else in sources.
    Disk,
};

/// @brief Where one package's tree is actually built.
enum class BuildTreeLocation : std::uint8_t
{
    Sources,
    Ram,
    Disk,
};

/// @brief Parses a placement name (`sources`, `auto`, `ram`, or `disk`).
/// @param name Name as written in `[build].build_tree_placement` or `--build-tree`.
/// @return The placement, or nothing for an unknown name.
/// @throws None.
[[nodiscard]] std::optional<BuildTreePlacement> parse_build_tree_placement(std::string_view name);

/// @brief Returns the name of a placement.
/// @param placement Placement.
/// @return `sources`, `auto`, `ram`, or `disk`.
/// @throws None.
[[nodiscard]] std::string_view build_tree_placement_name(BuildTreePlacement placement);

/// @brief Returns the name of a location.
/// @param location Location.
/// @return `sources`, `RAM`, or `fast disk`.
/// @throws None.
[[nodiscard]] std::string_view build_tree_location_name(BuildTreeLocation location);

/// @brief Result of the short write benchmark of one directory.
struct StorageSpeed
{
    /// @brief Sequential write speed with the data flushed to the device, in MiB/s.
    double sequential_mib_s = 0.0;
    /// @brief Small files created, flushed, and removed per second.
    double files_per_second = 0.0;
    /// @brief Time of the whole fixed workload in seconds; lower is faster.
    double seconds = 0.0;
};

/// @brief Measures how fast a directory takes the writes of a build.
///
/// @details Writes @p sequential_bytes in 1 MiB blocks and flushes them
/// (`fdatasync`), then creates @p small_files files of 4 KiB, flushes the
/// filesystem (`syncfs`), and removes them. A slow USB stick or an old disk
/// takes seconds; an SSD or RAM a fraction of one. The files go to a temporary
/// directory inside @p directory, which is removed afterwards.
///
/// @param directory Existing writable directory to measure.
/// @param sequential_bytes Bytes of the sequential part.
/// @param small_files Number of small files.
/// @return Measured speed, or nothing when the directory cannot be written.
/// @throws None.
[[nodiscard]] std::optional<StorageSpeed>
measure_storage_speed(const std::filesystem::path &directory,
                      std::uint64_t sequential_bytes = std::uint64_t{32} << 20U,
                      unsigned small_files = 256);

/// @brief Formats a benchmark result for the console.
/// @param speed Measured speed.
/// @return Text such as `412 MiB/s, 3150 files/s (0.16 s)`.
/// @throws None.
[[nodiscard]] std::string format_storage_speed(const StorageSpeed &speed);

/// @brief Sums the sizes of the regular files below a directory (symbolic links not followed).
/// @param directory Directory to measure.
/// @return Size in KiB; 0 when the directory cannot be read.
/// @throws None.
[[nodiscard]] std::int64_t directory_size_kb(const std::filesystem::path &directory);

/// @brief Estimates the largest size of a package's build tree.
///
/// @details A tree measured in an earlier build counts with 10% margin. Without
/// one, the disk space the book gives (which also covers the installed files and
/// tests, so it is on the safe side) is used; without that, 2 GiB.
///
/// @param previous_tree_kb Tree size measured after an earlier build, or 0.
/// @param estimated_disk_mb Disk space the book gives for the package, or 0.
/// @return Estimated size in KiB.
/// @throws None.
[[nodiscard]] std::int64_t estimate_build_tree_kb(std::int64_t previous_tree_kb,
                                                  double estimated_disk_mb);

/// @brief What the placement of one package is decided from.
struct PlacementInputs
{
    BuildTreePlacement placement = BuildTreePlacement::Sources;
    /// @brief Estimated tree size (estimate_build_tree_kb).
    std::int64_t tree_kb = 0;
    /// @brief Memory the package's jobs are expected to need.
    std::int64_t job_memory_kb = 0;
    /// @brief Memory usable now (MemAvailable, or the cgroup's room).
    std::int64_t available_kb = 0;
    /// @brief Memory kept free for the host.
    std::int64_t reserve_kb = 0;
    /// @brief Free space of the RAM filesystem, or nothing when there is none.
    std::optional<std::int64_t> ram_free_kb;
    /// @brief Free space of the fast disk, or nothing when none is configured.
    std::optional<std::int64_t> disk_free_kb;
    /// @brief Benchmark of the sources directory, when measured.
    std::optional<StorageSpeed> sources_speed;
    /// @brief Benchmark of the fast disk, when measured.
    std::optional<StorageSpeed> disk_speed;
    /// @brief The tree must stay in sources (kept build trees).
    bool pinned_to_sources = false;
};

/// @brief Where a package is built and why.
struct PlacementDecision
{
    BuildTreeLocation location = BuildTreeLocation::Sources;
    /// @brief Reason for the console and the package log; empty for plain `sources`.
    std::string reason;
};

/// @brief Chooses where one package's tree is built.
///
/// @details RAM is taken when the tree with 25% margin fits in the RAM
/// filesystem and, together with the jobs' memory and the reserve, in the
/// memory usable now. The fast disk is taken when the tree with 25% margin
/// fits in its free space; in `auto` mode only when it is not measured to be
/// slower than the sources directory (it must take at most 80% of its time).
///
/// @param inputs Placement mode, sizes, and measurements.
/// @return Location and the reason it was chosen.
/// @throws None.
[[nodiscard]] PlacementDecision choose_build_tree_location(const PlacementInputs &inputs);

/// @brief Names the tree directory of one rootfs below a shared tree directory.
///
/// @details Builds of different rootfs paths get different directories, so
/// one never removes the trees of another (a running or a resumable build).
///
/// @param rootfs Target rootfs of the build.
/// @return `rootfs-<16 hex digits>`, from the absolute, normalized path.
/// @throws None.
[[nodiscard]] std::string rootfs_tree_key(const std::filesystem::path &rootfs);

/// @brief Directory of the trees built in RAM for one rootfs.
/// @param ram_tree_dir RAM directory (`/dev/shm`).
/// @param rootfs Target rootfs of the build.
/// @return `<ram_tree_dir>/alfs-next-<uid>/<rootfs_tree_key>`.
/// @throws None.
[[nodiscard]] std::filesystem::path ram_build_tree_directory(const std::filesystem::path &ram_tree_dir,
                                                             const std::filesystem::path &rootfs);

/// @brief Directory of the trees built on the fast disk for one rootfs.
/// @param build_tree_dir Fast disk directory.
/// @param rootfs Target rootfs of the build.
/// @return `<build_tree_dir>/alfs-next-trees/<rootfs_tree_key>`.
/// @throws None.
[[nodiscard]] std::filesystem::path disk_build_tree_directory(const std::filesystem::path &build_tree_dir,
                                                              const std::filesystem::path &rootfs);

/// @brief Creates a directory that only the caller can use, or checks an existing one.
///
/// @details The RAM directory (`/dev/shm`) is writable by every user, who
/// could create the predictable `alfs-next-<uid>` first or put a symbolic link
/// there. The directory is created with mode 0700; an existing one must be a
/// real directory owned by the effective user without group or other access.
///
/// @param directory Directory whose parent exists.
/// @throws std::runtime_error If it cannot be created or is not private.
void ensure_private_directory(const std::filesystem::path &directory);
} // namespace alfs::runner
