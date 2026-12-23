#pragma once

/// @file
/// @brief Internal declarations shared by the ImageBuilder*.cpp files; not installed.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/ImageBuilder.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/RootfsDeploy.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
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

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

/// @brief Helpers shared between the ImageBuilder implementation files.
namespace alfs::runner::detail
{

/// @brief Bytes per sector of a disk image.
inline constexpr std::uint64_t kSectorBytes = 512;

/// @brief One mebibyte in bytes.
inline constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;

/// @brief One gibibyte in bytes.
inline constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;

/// @brief Architecture family and boot partitions of one disk image.
struct ImageBoot
{
    /// @brief The image is for an x86_64 system.
    bool x86_64 = false;
    /// @brief The image is for a 32-bit x86 system, which boots through the BIOS only.
    bool x86_32 = false;
    /// @brief The image gets a BIOS boot partition and GRUB's BIOS boot loader.
    bool has_bios = false;
    /// @brief The image gets an EFI system partition.
    bool has_esp = false;
};

/// @brief Partition positions, image size, and stable identifiers of one disk image.
struct ImageLayout
{
    /// @brief Architecture family and boot partitions.
    ImageBoot boot;
    /// @brief Absolute output path plus distribution name; seeds every identifier.
    std::string seed;
    /// @brief GPT disk identifier.
    std::string disk_uuid;
    /// @brief BIOS boot partition identifier.
    std::string bios_uuid;
    /// @brief EFI system partition identifier.
    std::string esp_uuid;
    /// @brief Root partition identifier (PARTUUID).
    std::string root_uuid;
    /// @brief Root file system identifier (UUID).
    std::string fs_uuid;
    /// @brief First sector of the BIOS boot partition.
    std::uint64_t bios_start = 0;
    /// @brief Sectors of the BIOS boot partition.
    std::uint64_t bios_size = 0;
    /// @brief First sector of the EFI system partition.
    std::uint64_t esp_start = 0;
    /// @brief Sectors of the EFI system partition; 0 without one.
    std::uint64_t esp_size = 0;
    /// @brief First sector of the root partition.
    std::uint64_t root_start = 0;
    /// @brief Sectors of the root partition.
    std::uint64_t root_size = 0;
    /// @brief Size of the whole image in bytes.
    std::uint64_t disk_bytes = 0;
    /// @brief GPT number of the root partition, counted from 1.
    int root_partition_number = 0;
};

/// @brief Kernel, initramfs, and kernel release an image boots.
struct BootFiles
{
    /// @brief Kernel image (`vmlinuz*` or `bzImage*` in `/boot`).
    std::filesystem::path kernel;
    /// @brief Initramfs (`initrd*` or `initramfs*` in `/boot`); empty without one.
    std::filesystem::path initramfs;
    /// @brief Kernel release, or `unknown`.
    std::string kernel_version;
};

/// @brief Produces a stable UUID-shaped identifier for one image component.
/// @param seed Stable image identity string.
/// @param label Component discriminator.
/// @return RFC-4122 version-4 and variant-formatted UUID text.
/// @throws None.
std::string stable_uuid(std::string_view seed, std::string_view label);

/// @brief Decides the image's boot partitions and refuses unsupported image options.
///
/// @param opts Image options: root file system type, target architecture, boot mode, ESP size,
///        and kernel command line.
/// @return The architecture family and the boot partitions the image gets.
/// @throws std::runtime_error If the file system type, architecture, boot mode, ESP size, or
///         kernel command line is unsupported.
ImageBoot checked_image_boot(const ImageBuildOptions &opts);

/// @brief Computes the partition positions, the image size, and the stable identifiers.
///
/// @param plan Plan whose distribution name seeds the identifiers with the output path.
/// @param opts Image options: output file, disk size, ESP size, rootfs, and sources directory.
/// @param boot Architecture family and boot partitions from checked_image_boot().
/// @return The layout. An `auto` disk size is the rootfs size (without the sources directory)
///         plus a quarter and 512 MiB, at least 2 GiB, rounded up to a whole MiB (the
///         M and G sizes are whole MiB already), so the image holds whole sectors and its
///         backup GPT header stays in the last one.
/// @throws std::runtime_error If a size is malformed, overflows, or leaves no room for the
///         partitions.
ImageLayout plan_image_layout(const core::BuildPlan &plan, const ImageBuildOptions &opts,
                              const ImageBoot &boot);

/// @brief Finds the kernel, the initramfs, and the kernel release in a root filesystem.
///
/// @details Of several matching names in `/boot`, the last in sorted order wins. The release is
/// the kernel file name after its first `-`; when `/lib/modules` holds no tree of that name but
/// exactly one tree, that tree's name is the release.
///
/// @param rootfs Root filesystem whose `/boot` and `/lib/modules` are read.
/// @return The kernel, the initramfs (empty without one), and the release (`unknown` when
///         neither source names one).
/// @throws std::runtime_error If `/boot` holds no kernel image.
/// @throws std::filesystem::filesystem_error If a directory cannot be read.
BootFiles find_boot_files(const std::filesystem::path &rootfs);

/// @brief Prints the `[IMAGE]` lines of a dry run: format, boot mode, size, partitions,
/// initramfs, and the host tools a real run would use.
///
/// @param opts Image options: boot mode, initramfs generation, and the rootfs.
/// @param format Output format.
/// @param layout Image layout.
/// @param boot_files Boot files found in the rootfs.
/// @return None.
/// @throws None.
void print_image_preview(const ImageBuildOptions &opts, ImageFormat format,
                         const ImageLayout &layout, const BootFiles &boot_files);

/// @brief Removes a temporary directory after the image build completes.
class TemporaryDirectory
{
public:
    /// @brief Creates a private (mode 0700) directory beneath the host temporary root.
    ///
    /// @details mkdtemp() picks an unpredictable name and fails instead of
    /// reusing an existing path, so another local user cannot plant the
    /// directory; the staged system's /etc/shadow is copied into it.
    ///
    /// @param label Prefix used to distinguish image staging directories.
    /// @throws std::runtime_error If a directory cannot be created.
    explicit TemporaryDirectory(std::string_view label)
    {
        std::string pattern =
            (std::filesystem::temp_directory_path() / (std::string(label) + "-XXXXXX")).string();
        if (::mkdtemp(pattern.data()) == nullptr)
            throw std::runtime_error("Unable to create a temporary directory " + pattern + ": " +
                                     core::errno_text(errno));
        path_ = pattern;
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;

    /// @brief Removes the owned temporary directory without throwing.
    /// @throws None.
    ~TemporaryDirectory()
    {
        try
        {
            // The staged rootfs may hold read-only directories.
            remove_tree_forcibly(path_);
        }
        catch (...)
        {
            // Ignored: a destructor must not throw.
        }
    }

    /// @brief Returns the temporary directory path.
    /// @return Directory owned by this guard.
    /// @throws None.
    const std::filesystem::path &path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// @brief Locates an executable helper inside a target root filesystem.
/// @param rootfs Target root filesystem to search.
/// @param name Executable basename.
/// @return Its host path, or an empty path when it is unavailable.
/// @throws None.
std::filesystem::path find_rootfs_executable(const std::filesystem::path &rootfs,
                                             std::string_view name);

/// @brief Gives every inode of a root filesystem image its owner in the target.
///
/// @details mkfs.ext4 -d copies the owners of the staged files, which a
/// rootless build owns itself. Every entry of @p staged_rootfs gets its
/// recorded owner from the ownership map, or root (0:0), in one debugfs run.
/// debugfs exits with 0 even when a command fails, so its error output is
/// checked instead.
///
/// @param staged_rootfs Tree the partition was made from.
/// @param owners Recorded owners keyed by in-root path.
/// @param partition ext4 partition image.
/// @param work_dir Directory for the script and the log.
/// @throws std::runtime_error If debugfs fails or reports an error.
void apply_image_ownership(const std::filesystem::path &staged_rootfs,
                           const std::map<std::string, ArchiveOwnership> &owners,
                           const std::filesystem::path &partition,
                           const std::filesystem::path &work_dir);

/// @brief Resolves a configured sources directory to its rootfs-relative location.
/// @param rootfs Root filesystem directory.
/// @param sources_dir Configured source archive directory.
/// @return Contained relative path, or empty when sources_dir is outside rootfs.
/// @throws std::filesystem::filesystem_error If path normalization fails.
std::filesystem::path sources_path_relative_to_root(const std::filesystem::path &rootfs,
                                                    const std::filesystem::path &sources_dir);

/// @brief Copies a rootfs into an image staging tree.
///
/// @details Uses the deploy copier without setting owners: it leaves out the
/// same paths as `deploy` (sources, the contents of /tmp, alfs-next's lock
/// and overlay journal) and keeps modes (set-user-ID, sticky /tmp), hard
/// links, symbolic links, times, and extended attributes. Owners are set in
/// the partition afterwards (apply_image_ownership).
///
/// @param rootfs Source root filesystem.
/// @param destination Staging root filesystem.
/// @param sources_dir Configured sources directory (skipped when inside @p rootfs).
/// @throws std::runtime_error If a filesystem entry cannot be copied.
void copy_staged_rootfs(const std::filesystem::path &rootfs,
                        const std::filesystem::path &destination,
                        const std::filesystem::path &sources_dir);

/// @brief Estimates copied filesystem bytes without configured sources or temporary trees.
/// @param rootfs Root filesystem to inspect.
/// @param sources_relative Configured sources directory relative to rootfs, if contained.
/// @return Aggregate regular-file size in bytes.
std::uint64_t estimate_rootfs_size(const std::filesystem::path &rootfs,
                                   const std::filesystem::path &sources_relative);

/// @brief Rewrites fstab with stable partition identifiers for image boot.
/// @param rootfs Staged root filesystem.
/// @param root_partuuid Root partition UUID.
/// @param esp_partuuid EFI System Partition UUID when present.
/// @param has_esp Whether the layout includes an EFI System Partition.
/// @throws std::runtime_error If the fstab cannot be written.
void rewrite_fstab(const std::filesystem::path &rootfs, std::string_view root_partuuid,
                   std::string_view esp_partuuid, bool has_esp);

/// @brief Runs a host executable with explicit arguments and optional standard input.
/// @param arguments Executable name followed by argv values.
/// @param input Bytes to provide through standard input.
/// @param stdout_file File that receives standard output; empty inherits it.
/// @param stderr_file File that receives standard error; empty inherits it.
/// @return Exit status of the child process (128 when it died by a signal).
/// @throws std::runtime_error If process setup or waiting fails.
int run_process(const std::vector<std::string> &arguments, std::string_view input = {},
                const std::filesystem::path &stdout_file = {},
                const std::filesystem::path &stderr_file = {});

} // namespace alfs::runner::detail
