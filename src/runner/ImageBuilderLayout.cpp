#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/runner/ImageBuilder.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ImageBuilderDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
/// @brief Aligns a sector number upward to a 2048-sector boundary.
/// @param sectors Unaligned sector count.
/// @return 1 MiB-aligned sector count.
std::uint64_t align_sectors(std::uint64_t sectors)
{
    return ((sectors + 2047) / 2048) * 2048;
}
} // namespace

namespace detail
{
std::string stable_uuid(std::string_view seed, std::string_view label)
{
    std::array<std::uint8_t, 16> bytes{};
    std::uint64_t a = 1469598103934665603ULL;
    std::uint64_t b = 1099511628211ULL;
    for (const char ch : seed)
    {
        a = (a ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
        b = (b ^ static_cast<unsigned char>(ch + 31)) * 1469598103934665603ULL;
    }
    for (const char ch : label)
    {
        a = (a ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
        b = (b ^ static_cast<unsigned char>(ch + 17)) * 1469598103934665603ULL;
    }
    for (std::size_t i = 0; i < 8; ++i)
    {
        bytes[i] = static_cast<std::uint8_t>(a >> (i * 8));
        bytes[i + 8] = static_cast<std::uint8_t>(b >> (i * 8));
    }
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80);
    std::ostringstream result;
    result << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            result << '-';
        result << std::setw(2) << static_cast<unsigned>(bytes[i]);
    }
    return result.str();
}

ImageBoot checked_image_boot(const ImageBuildOptions &opts)
{
    const bool x86_64 = opts.target_arch == "x86_64" || opts.target_arch == "x86-64";
    // A 32-bit x86 system boots through the BIOS only: the x86_64 EFI loader cannot
    // start its kernel, so its hybrid image has no EFI system partition.
    const bool x86_32 = core::is_x86_32_arch(opts.target_arch);
    const bool has_bios = (x86_64 || x86_32) &&
                          (opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Bios);
    const bool has_esp =
        !x86_32 && (opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Uefi);
    if (opts.root_fstype != "ext4")
        throw std::runtime_error("ImageBuilder currently supports ext4 root filesystems only.");
    if (!x86_64 && !x86_32 && opts.target_arch != "aarch64")
        throw std::runtime_error(
            "ImageBuilder supports x86_64, 32-bit x86 (i686, i586), and aarch64 targets only.");
    if (opts.boot_mode == BootMode::Bios && !x86_64 && !x86_32)
        throw std::runtime_error("Legacy BIOS boot is available only for x86 images.");
    if (opts.boot_mode == BootMode::Uefi && x86_32)
        throw std::runtime_error("A 32-bit x86 image (target_arch " + opts.target_arch +
                                 ") boots through the BIOS only: the x86_64 EFI loader cannot "
                                 "start its kernel. Use --boot bios.");
    // FAT32 needs at least 65525 clusters; with one-sector clusters that is ~33 MiB.
    if (has_esp && opts.esp_size_mb < 33)
        throw std::runtime_error("ESP size must be at least 33 MiB (FAT32 minimum).");
    if (opts.kernel_cmdline.find_first_of("\r\n") != std::string::npos ||
        opts.kernel_cmdline.find('\0') != std::string::npos)
        throw std::runtime_error("Kernel command line must not contain newline or NUL characters.");
    return {.x86_64 = x86_64, .x86_32 = x86_32, .has_bios = has_bios, .has_esp = has_esp};
}

ImageLayout plan_image_layout(const core::BuildPlan &plan, const ImageBuildOptions &opts,
                              const ImageBoot &boot)
{
    const bool has_bios = boot.has_bios;
    const bool has_esp = boot.has_esp;
    const auto excluded_sources = sources_path_relative_to_root(opts.rootfs_dir, opts.sources_dir);
    const std::uint64_t requested_size = parse_disk_size_bytes(opts.disk_size);
    const std::string seed =
        std::filesystem::absolute(opts.output_file).lexically_normal().string() + plan.distro_name;
    const std::string disk_uuid = stable_uuid(seed, "disk");
    const std::string bios_uuid = stable_uuid(seed, "bios");
    const std::string esp_uuid = stable_uuid(seed, "esp");
    const std::string root_uuid = stable_uuid(seed, "root-part");
    const std::string fs_uuid = stable_uuid(seed, "root-fs");
    const std::uint64_t bios_start = 2048;
    const std::uint64_t bios_size = 2048;
    const std::uint64_t esp_start = has_bios ? align_sectors(bios_start + bios_size) : 2048;
    if (has_esp && opts.esp_size_mb > std::numeric_limits<std::uint64_t>::max() / kMiB)
        throw std::runtime_error("ESP size overflows the GPT sector count.");
    const std::uint64_t esp_size = has_esp ? opts.esp_size_mb * (kMiB / kSectorBytes) : 0;
    if (esp_size > std::numeric_limits<std::uint64_t>::max() - esp_start - 2047)
        throw std::runtime_error("ESP size overflows the GPT partition layout.");
    const std::uint64_t root_start = align_sectors(has_esp ? esp_start + esp_size : esp_start);
    const int root_partition_number = (has_bios ? 1 : 0) + (has_esp ? 1 : 0) + 1;
    std::uint64_t disk_bytes = requested_size;
    if (disk_bytes == 0)
    {
        const std::uint64_t used = estimate_rootfs_size(opts.rootfs_dir, excluded_sources);
        // One more MiB of headroom than the sum needs, for rounding it up below.
        if (used > (std::numeric_limits<std::uint64_t>::max() - 513 * kMiB) / 5 * 4)
            throw std::runtime_error("Automatic image size calculation overflow.");
        // Whole mebibytes: a file of whole sectors keeps the backup GPT header in the last
        // sector of the disk a virtual machine sees (QEMU rounds a raw file up to a sector).
        const std::uint64_t estimate = std::max(2 * kGiB, used + used / 4 + 512 * kMiB);
        disk_bytes = (estimate + kMiB - 1) / kMiB * kMiB;
    }
    if (disk_bytes / kSectorBytes <= root_start + 2048)
        throw std::runtime_error("Disk image size is too small for the requested partitions.");
    if (disk_bytes > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
        throw std::runtime_error("Disk image size exceeds host file-offset limits.");
    const std::uint64_t root_size = disk_bytes / kSectorBytes - root_start - 2048;
    return {.boot = boot,
            .seed = seed,
            .disk_uuid = disk_uuid,
            .bios_uuid = bios_uuid,
            .esp_uuid = esp_uuid,
            .root_uuid = root_uuid,
            .fs_uuid = fs_uuid,
            .bios_start = bios_start,
            .bios_size = bios_size,
            .esp_start = esp_start,
            .esp_size = esp_size,
            .root_start = root_start,
            .root_size = root_size,
            .disk_bytes = disk_bytes,
            .root_partition_number = root_partition_number};
}

BootFiles find_boot_files(const std::filesystem::path &rootfs)
{
    const std::filesystem::path kernel_dir = rootfs / "boot";
    std::filesystem::path kernel_path;
    std::filesystem::path initramfs_path;
    if (std::filesystem::is_directory(kernel_dir))
    {
        std::vector<std::filesystem::path> boot_entries;
        for (const auto &entry : std::filesystem::directory_iterator(kernel_dir))
            boot_entries.push_back(entry.path());
        std::ranges::sort(boot_entries);
        for (const auto &entry_path : boot_entries)
        {
            const std::string name = entry_path.filename().string();
            if (std::filesystem::is_regular_file(entry_path) &&
                (name.starts_with("vmlinuz") || name.starts_with("bzImage")))
                kernel_path = entry_path;
            if (std::filesystem::is_regular_file(entry_path) &&
                (name.starts_with("initrd") || name.starts_with("initramfs")))
                initramfs_path = entry_path;
        }
    }
    if (kernel_path.empty())
        throw std::runtime_error("No kernel image was found under " + kernel_dir.string());
    std::string kernel_version;
    const std::string kernel_filename = kernel_path.filename().string();
    const auto kernel_separator = kernel_filename.find('-');
    if (kernel_separator != std::string::npos)
        kernel_version = kernel_filename.substr(kernel_separator + 1);
    const auto modules_dir = rootfs / "lib/modules";
    if (std::filesystem::is_directory(modules_dir))
    {
        std::vector<std::filesystem::path> module_versions;
        for (const auto &entry : std::filesystem::directory_iterator(modules_dir))
            if (entry.is_directory())
                module_versions.push_back(entry.path());
        std::ranges::sort(module_versions);
        if (!kernel_version.empty() && std::filesystem::is_directory(modules_dir / kernel_version))
        {
            // The kernel filename and module tree agree; retain that release.
        }
        else if (module_versions.size() == 1)
            kernel_version = module_versions.back().filename().string();
    }
    if (kernel_version.empty())
    {
        kernel_version = "unknown";
    }
    return {.kernel = kernel_path, .initramfs = initramfs_path, .kernel_version = kernel_version};
}

void print_image_preview(const ImageBuildOptions &opts, ImageFormat format,
                         const ImageLayout &layout, const BootFiles &boot_files)
{
    std::cout << "[IMAGE] GPT disk UUID: " << layout.disk_uuid << "\n"
              << "[IMAGE] Format: " << (format == ImageFormat::Qcow2 ? "qcow2" : "raw") << "\n"
              << "[IMAGE] Boot mode: "
              << (opts.boot_mode == BootMode::Hybrid ? "hybrid"
                  : opts.boot_mode == BootMode::Uefi ? "uefi"
                                                     : "bios")
              << "\n"
              << "[IMAGE] Size: " << layout.disk_bytes << " bytes\n"
              << "[IMAGE] BIOS partition: "
              << (layout.boot.has_bios ? "start=" + std::to_string(layout.bios_start) +
                                             ", size=" + std::to_string(layout.bios_size) +
                                             " sectors, PARTUUID=" + layout.bios_uuid
                                       : "none")
              << "\n"
              << "[IMAGE] ESP partition: "
              << (layout.boot.has_esp ? "start=" + std::to_string(layout.esp_start) +
                                            ", size=" + std::to_string(layout.esp_size) +
                                            " sectors, PARTUUID=" + layout.esp_uuid
                                      : "none")
              << "\n"
              << "[IMAGE] Root partition: start=" << layout.root_start
              << ", size=" << layout.root_size << " sectors, PARTUUID=" << layout.root_uuid
              << ", UUID=" << layout.fs_uuid << "\n"
              << "[IMAGE] Initramfs: "
              << (boot_files.initramfs.empty() && opts.generate_initramfs
                      ? (!find_rootfs_executable(opts.rootfs_dir, "dracut").empty() ||
                                 !find_rootfs_executable(opts.rootfs_dir, "mkinitfs").empty()
                             ? "generate in ChrootRoot context"
                             : "generate rootlessly with newc + compression")
                  : boot_files.initramfs.empty() ? "disabled"
                                                 : boot_files.initramfs.string())
              << "\n"
              << "[IMAGE] Planned tools: built-in GPT/FAT32 writer, mkfs.ext4 debugfs"
              << (layout.boot.has_esp ? " grub-mkstandalone (unless an EFI loader is staged)" : "")
              << (layout.boot.has_bios ? " grub-mkimage (boot.img/core.img embedded by alfs-next)"
                                       : "")
              << "\n";
}
} // namespace detail

/// @brief Converts a textual disk format to its typed representation.
/// @param value Format name, either raw or qcow2.
/// @return The matching disk image format.
/// @throws std::runtime_error If the value is unsupported.
ImageFormat parse_image_format(std::string_view value)
{
    if (value == "raw")
        return ImageFormat::Raw;
    if (value == "qcow2")
        return ImageFormat::Qcow2;
    throw std::runtime_error("Image format must be raw or qcow2.");
}

/// @brief Converts a textual boot mode to its typed representation.
/// @param value Boot mode, either hybrid, uefi, or bios.
/// @return The matching boot mode.
/// @throws std::runtime_error If the value is unsupported.
BootMode parse_boot_mode(std::string_view value)
{
    if (value == "hybrid")
        return BootMode::Hybrid;
    if (value == "uefi")
        return BootMode::Uefi;
    if (value == "bios")
        return BootMode::Bios;
    throw std::runtime_error("Boot mode must be hybrid, uefi, or bios.");
}

/// @brief Parses a binary disk size with M/G suffixes.
/// @param value Size string, such as 512M or 4G; auto returns zero.
/// @return The requested size in bytes, or zero when value is auto.
/// @throws std::runtime_error If the size is malformed or overflows.
std::uint64_t parse_disk_size_bytes(std::string_view value)
{
    if (value == "auto")
        return 0;
    if (value.size() < 2)
        throw std::runtime_error(
            "Disk size must be auto or a positive integer followed by M or G.");
    const char suffix = value.back();
    const std::uint64_t multiplier = suffix == 'M' ? kMiB : suffix == 'G' ? kGiB : 0;
    if (multiplier == 0)
        throw std::runtime_error("Disk size suffix must be M or G.");
    std::uint64_t amount = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size() - 1, amount);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() - 1 || amount == 0 ||
        amount > std::numeric_limits<std::uint64_t>::max() / multiplier)
        throw std::runtime_error("Disk size is malformed or overflows bytes.");
    return amount * multiplier;
}

} // namespace alfs::runner
