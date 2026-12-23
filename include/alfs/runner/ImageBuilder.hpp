#pragma once

#include "alfs/core/BuildPlan.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief Selects the container format used for a generated disk image.
enum class ImageFormat
{
    Raw,
    Qcow2
};

/// @brief Selects firmware boot support in a generated disk image.
enum class BootMode
{
    Hybrid,
    Uefi,
    Bios
};

/// @brief Converts a textual disk format to its typed representation.
/// @param value Format name, either raw or qcow2.
/// @return The matching disk image format.
/// @throws std::runtime_error If the value is unsupported.
[[nodiscard]] ImageFormat parse_image_format(std::string_view value);

/// @brief Converts a textual boot mode to its typed representation.
/// @param value Boot mode, either hybrid, uefi, or bios.
/// @return The matching boot mode.
/// @throws std::runtime_error If the value is unsupported.
[[nodiscard]] BootMode parse_boot_mode(std::string_view value);

/// @brief Parses a binary disk size with M/G suffixes.
/// @param value Size string, such as 512M or 4G; auto returns zero.
/// @return The requested size in bytes, or zero when value is auto.
/// @throws std::runtime_error If the size is malformed or overflows.
[[nodiscard]] std::uint64_t parse_disk_size_bytes(std::string_view value);

/// @brief Carries filesystem, partition, boot, and output choices for an image build.
struct ImageBuildOptions
{
    /// @brief Root filesystem to stage into the image.
    std::filesystem::path rootfs_dir = "/mnt/lfs";
    /// @brief Source directory excluded from rootfs staging.
    std::filesystem::path sources_dir = "/mnt/lfs/sources";
    /// @brief Logs directory of the build, read for `ownership-map.tsv` only when the rootfs has
    /// no ownership map of its own (built before alfs-next kept it in `var/lib/alfs`).
    std::filesystem::path log_dir = "./logs";
    /// @brief Final raw or qcow2 output path.
    std::filesystem::path output_file = "./alfs-disk.img";
    /// @brief Requested container format; output suffix is used when not explicit.
    ImageFormat format = ImageFormat::Raw;
    /// @brief Whether format was explicitly supplied by the caller.
    bool format_explicit = false;
    /// @brief Firmware boot mode to install.
    BootMode boot_mode = BootMode::Hybrid;
    /// @brief Whether to generate a missing initramfs.
    bool generate_initramfs = true;
    /// @brief Requested disk size, or auto for a filesystem estimate.
    std::string disk_size = "auto";
    /// @brief EFI System Partition capacity in MiB.
    std::uint64_t esp_size_mb = 256;
    /// @brief Root filesystem type supported by the image builder.
    std::string root_fstype = "ext4";
    /// @brief Kernel command line used for the boot entry.
    std::string kernel_cmdline = "rw quiet";
    /// @brief Target CPU architecture used to select partition and EFI types.
    std::string target_arch = "x86_64";
    /// @brief Print image actions without writing files.
    bool dry_run = false;
};

/// @brief Creates a bootable disk image without requiring host root privileges.
class ImageBuilder
{
public:
    /// @brief Stages a root filesystem and builds the requested disk layout.
    /// @param plan Loaded plan supplying the target architecture and rootfs metadata.
    /// @param opts Image paths, layout, boot, and dry-run options.
    /// @return None.
    /// @throws std::runtime_error If validation, staging, or a host tool fails, or if a rootfs
    ///         alfs-next built has no ownership map and the logs directory holds neither
    ///         `ownership-map.tsv` nor `build-state.json` (the recorded owners would be lost).
    static void build(const core::BuildPlan &plan, const ImageBuildOptions &opts);

    /// @brief Writes a CPIO newc archive of a minimal initramfs tree.
    /// @param rootfs Root filesystem supplying commands and kernel modules.
    /// @param kernel_version Kernel release used to select module files.
    /// @param output_file Destination for the generated compressed archive.
    /// @param root_partuuid PARTUUID the init script must mount as root.
    /// @return None.
    /// @throws std::runtime_error If files cannot be staged or written.
    static void create_newc_initramfs(const std::filesystem::path &rootfs,
                                      std::string_view kernel_version,
                                      const std::filesystem::path &output_file,
                                      std::string_view root_partuuid);

    /// @brief Writes an uncompressed newc archive for structural validation and reuse.
    /// @param tree Root tree to archive.
    /// @param output_file Destination CPIO file.
    /// @return None.
    /// @throws std::runtime_error If an entry cannot be read or written.
    static void write_newc_archive(const std::filesystem::path &tree,
                                   const std::filesystem::path &output_file);

    /// @brief Copies a root filesystem into a staging tree while excluding transient sources.
    /// @param rootfs Source filesystem tree.
    /// @param destination Empty or existing destination staging directory.
    /// @param sources_dir Configured source directory, which may be inside rootfs.
    /// @return None.
    /// @throws std::runtime_error If a filesystem entry cannot be copied.
    static void stage_rootfs(const std::filesystem::path &rootfs,
                             const std::filesystem::path &destination,
                             const std::filesystem::path &sources_dir);
};
} // namespace alfs::runner
