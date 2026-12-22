#include "alfs/runner/ImageBuilder.hpp"

#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PendingFile.hpp"
#include "alfs/runner/RootfsDeploy.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <exception>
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
#include "ImageBuilderDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
constexpr std::uint64_t kSectorBytes = 512;

constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;

constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
} // namespace

namespace detail
{
int run_process(const std::vector<std::string> &arguments, std::string_view input,
                const std::filesystem::path &stdout_file, const std::filesystem::path &stderr_file)
{
    // Everything the child needs is prepared before fork(): it may only make
    // async-signal-safe calls.
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 1);
    for (const std::string &argument : arguments)
        argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);
    const auto open_output = [](const std::filesystem::path &path)
    {
        if (path.empty())
            return -1;
        const int descriptor =
            ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (descriptor < 0)
            throw std::runtime_error("Unable to create " + path.string() + ": " +
                                     core::errno_text(errno));
        return descriptor;
    };
    const int out_descriptor = open_output(stdout_file);
    int err_descriptor = -1;
    std::array<int, 2> pipe_fds{-1, -1};
    const auto close_all = [&]
    {
        for (const int descriptor : {out_descriptor, err_descriptor, pipe_fds[0], pipe_fds[1]})
            if (descriptor >= 0)
                ::close(descriptor);
    };
    try
    {
        err_descriptor = open_output(stderr_file);
    }
    catch (...)
    {
        close_all();
        throw;
    }
    if (!input.empty() && ::pipe2(pipe_fds.data(), O_CLOEXEC) != 0)
    {
        close_all();
        throw std::runtime_error("Unable to create a tool input pipe.");
    }
    const pid_t child = fork();
    if (child < 0)
    {
        close_all();
        throw std::runtime_error("Unable to start host image tool.");
    }
    if (child == 0)
    {
        if (pipe_fds[0] >= 0 && ::dup2(pipe_fds[0], STDIN_FILENO) < 0)
            _exit(127);
        if (out_descriptor >= 0 && ::dup2(out_descriptor, STDOUT_FILENO) < 0)
            _exit(127);
        if (err_descriptor >= 0 && ::dup2(err_descriptor, STDERR_FILENO) < 0)
            _exit(127);
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    if (pipe_fds[0] >= 0)
    {
        ::close(pipe_fds[0]);
        pipe_fds[0] = -1;
    }
    bool input_failed = false;
    if (!input.empty())
    {
        std::size_t written = 0;
        while (written < input.size())
        {
            const ssize_t count =
                ::write(pipe_fds[1], input.data() + written, input.size() - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
            {
                input_failed = true;
                break;
            }
            written += static_cast<std::size_t>(count);
        }
    }
    close_all();
    int status = 0;
    while (::waitpid(child, &status, 0) < 0)
    {
        if (errno != EINTR)
            throw std::runtime_error("Unable to wait for host image tool.");
    }
    if (input_failed)
        throw std::runtime_error("Unable to provide input to host image tool.");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
} // namespace detail

namespace
{
/// @brief Checks whether an executable can be found through the host PATH.
/// @param name Executable name to locate.
/// @return True when an executable file is found.
bool executable_exists(std::string_view name)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
    const char *path_env = std::getenv("PATH");
    if (!path_env)
        return false;
    std::stringstream paths(path_env);
    std::string directory;
    while (std::getline(paths, directory, ':'))
    {
        if (directory.empty())
            directory = ".";
        const std::filesystem::path candidate = std::filesystem::path(directory) / name;
        struct stat info{};
        if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            ::access(candidate.c_str(), X_OK) == 0)
            return true;
    }
    return false;
}

/// @brief Produces a stable UUID-shaped identifier for one image component.
/// @param seed Stable image identity string.
/// @param label Component discriminator.
/// @return RFC-4122 version-4 and variant-formatted UUID text.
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

/// @brief Aligns a sector number upward to a 2048-sector boundary.
/// @param sectors Unaligned sector count.
/// @return 1 MiB-aligned sector count.
std::uint64_t align_sectors(std::uint64_t sectors)
{
    return ((sectors + 2047) / 2048) * 2048;
}

/// @brief Writes a byte range from a partition image into a sparse disk file.
/// @param source Partition image to copy.
/// @param destination Raw disk image to update.
/// @param offset Byte offset in the disk image.
/// @throws std::runtime_error If files cannot be opened or written.
void write_at_offset(const std::filesystem::path &source, const std::filesystem::path &destination,
                     std::uint64_t offset)
{
    std::ifstream input(source, std::ios::binary);
    std::fstream output(destination, std::ios::binary | std::ios::in | std::ios::out);
    if (!input || !output)
        throw std::runtime_error("Unable to open image partition files for copying.");
    // The disk image is a fresh sparse file, so runs of zeros are skipped
    // instead of written: the copy stays sparse and fast.
    std::array<char, std::size_t{1024} * 1024> buffer{};
    std::uint64_t position = offset;
    while (input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count <= 0)
            break;
        if (std::any_of(buffer.begin(), buffer.begin() + count,
                        [](char byte) { return byte != 0; }))
        {
            output.seekp(static_cast<std::streamoff>(position));
            output.write(buffer.data(), count);
        }
        position += static_cast<std::uint64_t>(count);
    }
    output.close();
    if (!input.eof() || !output)
        throw std::runtime_error("Unable to write partition data into the disk image.");
}

/// @brief Creates a sparse file of a given size.
/// @param path File to create or truncate.
/// @param size Size in bytes (greater than zero).
/// @throws std::runtime_error If the file cannot be created or sized.
void create_sparse_file(const std::filesystem::path &path, std::uint64_t size)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
        throw std::runtime_error("Unable to create " + path.string());
    file.seekp(static_cast<std::streamoff>(size - 1));
    file.put('\0');
    file.close();
    if (!file)
        throw std::runtime_error("Unable to size " + path.string() + " to " + std::to_string(size) +
                                 " bytes.");
}

/// @brief Creates the parent of an image output before its temporary file.
/// @param destination Requested final output path.
/// @return The destination, after creating its parent directory when needed.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
std::filesystem::path prepare_output_destination(const std::filesystem::path &destination)
{
    if (!destination.parent_path().empty())
        std::filesystem::create_directories(destination.parent_path());
    return destination;
}

/// @brief Holds an output file under a temporary name until it is complete.
///
/// @details The image is written next to its destination and renamed over it
/// only at the end, so a failed or interrupted build never leaves a
/// half-written image under the requested name (nor destroys an older one).
class PendingOutput
{
public:
    /// @brief Creates a unique temporary file next to @p destination.
    /// @param destination Final output path; its directory is created.
    /// @throws std::filesystem::filesystem_error If the directory cannot be created.
    /// @throws std::runtime_error If the temporary file cannot be created.
    explicit PendingOutput(const std::filesystem::path &destination)
        : temporary_(prepare_output_destination(destination), ".alfs-image-", 0666)
    {
    }
    PendingOutput(const PendingOutput &) = delete;
    PendingOutput &operator=(const PendingOutput &) = delete;
    PendingOutput(PendingOutput &&) = delete;
    PendingOutput &operator=(PendingOutput &&) = delete;

    /// @brief Removes the temporary file unless it was committed.
    /// @throws None.
    ~PendingOutput() = default;

    /// @brief Returns the temporary path to write.
    /// @return Temporary path.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const { return temporary_.path(); }

    /// @brief Releases the reserved name so an external tool can create its output.
    /// @throws std::runtime_error If the reserved file cannot be closed or removed.
    void release_path() { temporary_.release_path(); }

    /// @brief Takes ownership of an external tool's output, if it created one.
    /// @throws std::runtime_error If the output cannot be inspected.
    void adopt_path()
    {
        if (std::filesystem::exists(temporary_.path()))
            temporary_.adopt_path();
    }

    /// @brief Renames the finished file over the destination.
    /// @throws std::runtime_error If the temporary file changed or the rename fails.
    void commit() { temporary_.commit(); }

private:
    PendingFile temporary_;
};

/// @brief Writes the phases of an image build as `step` events.
///
/// @details `next` marks the previous phase `ok` and the new one `running`;
/// the destructor marks the last phase `ok`, or `failed` while an exception
/// leaves `ImageBuilder::build`.
class ImageSteps
{
public:
    ImageSteps() = default;
    ImageSteps(const ImageSteps &) = delete;
    ImageSteps &operator=(const ImageSteps &) = delete;
    ImageSteps(ImageSteps &&) = delete;
    ImageSteps &operator=(ImageSteps &&) = delete;

    /// @brief Ends the last phase.
    /// @throws None.
    ~ImageSteps() { finish(std::uncaught_exceptions() > exceptions_ ? "failed" : "ok"); }

    /// @brief Starts the next phase.
    /// @param id Stable step identifier.
    /// @param label Human-readable phase name.
    /// @throws None.
    void next(std::string_view id, std::string_view label)
    {
        finish("ok");
        id_ = id;
        label_ = label;
        EventStream::process().step(id_, label_, "running", "");
    }

private:
    /// @brief Writes the end of the current phase, if one is running.
    /// @param status `ok` or `failed`.
    /// @throws None.
    void finish(std::string_view status)
    {
        if (!id_.empty())
        {
            EventStream::process().step(id_, label_, status, "");
            id_.clear();
        }
    }

    std::string id_;
    std::string label_;
    int exceptions_ = std::uncaught_exceptions();
};
} // namespace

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

/// @brief Stages a root filesystem and builds the requested disk layout.
/// @param plan Loaded plan supplying the target architecture and rootfs metadata.
/// @param opts Image paths, layout, boot, and dry-run options.
/// @return None.
/// @throws std::runtime_error If validation, staging, or a host tool fails, or if the logs
///         directory holds neither `ownership-map.tsv` nor `build-state.json` next to a
///         rootfs alfs-next built (the recorded owners would be lost).
void ImageBuilder::build(const core::BuildPlan &plan, const ImageBuildOptions &opts)
{
    const ImageFormat format =
        opts.format_explicit
            ? opts.format
            : (opts.output_file.extension() == ".qcow2" ? ImageFormat::Qcow2 : opts.format);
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
    // Before the dry run returns, so a preview also names logs that would lose the owners.
    detail::require_ownership_logs(opts.log_dir, opts.rootfs_dir);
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
        if (used > (std::numeric_limits<std::uint64_t>::max() - 512 * kMiB) / 5 * 4)
            throw std::runtime_error("Automatic image size calculation overflow.");
        disk_bytes = std::max(2 * kGiB, used + used / 4 + 512 * kMiB);
    }
    if (disk_bytes / kSectorBytes <= root_start + 2048)
        throw std::runtime_error("Disk image size is too small for the requested partitions.");
    if (disk_bytes > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
        throw std::runtime_error("Disk image size exceeds host file-offset limits.");
    const std::uint64_t root_size = disk_bytes / kSectorBytes - root_start - 2048;
    const std::filesystem::path kernel_dir = opts.rootfs_dir / "boot";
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
    const auto modules_dir = opts.rootfs_dir / "lib/modules";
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
    if (opts.dry_run)
    {
        std::cout << "[IMAGE] GPT disk UUID: " << disk_uuid << "\n"
                  << "[IMAGE] Format: " << (format == ImageFormat::Qcow2 ? "qcow2" : "raw") << "\n"
                  << "[IMAGE] Boot mode: "
                  << (opts.boot_mode == BootMode::Hybrid ? "hybrid"
                      : opts.boot_mode == BootMode::Uefi ? "uefi"
                                                         : "bios")
                  << "\n"
                  << "[IMAGE] Size: " << disk_bytes << " bytes\n"
                  << "[IMAGE] BIOS partition: "
                  << (has_bios ? "start=" + std::to_string(bios_start) + ", size=" +
                                     std::to_string(bios_size) + " sectors, PARTUUID=" + bios_uuid
                               : "none")
                  << "\n"
                  << "[IMAGE] ESP partition: "
                  << (has_esp ? "start=" + std::to_string(esp_start) + ", size=" +
                                    std::to_string(esp_size) + " sectors, PARTUUID=" + esp_uuid
                              : "none")
                  << "\n"
                  << "[IMAGE] Root partition: start=" << root_start << ", size=" << root_size
                  << " sectors, PARTUUID=" << root_uuid << ", UUID=" << fs_uuid << "\n"
                  << "[IMAGE] Initramfs: "
                  << (initramfs_path.empty() && opts.generate_initramfs
                          ? (!find_rootfs_executable(opts.rootfs_dir, "dracut").empty() ||
                                     !find_rootfs_executable(opts.rootfs_dir, "mkinitfs").empty()
                                 ? "generate in ChrootRoot context"
                                 : "generate rootlessly with newc + compression")
                      : initramfs_path.empty() ? "disabled"
                                               : initramfs_path.string())
                  << "\n"
                  << "[IMAGE] Planned tools: built-in GPT/FAT32 writer, mkfs.ext4 debugfs"
                  << (has_esp ? " grub-mkstandalone (unless an EFI loader is staged)" : "")
                  << (has_bios ? " grub-mkimage (boot.img/core.img embedded by alfs-next)" : "")
                  << "\n";
        return;
    }

    ImageSteps steps;
    steps.next("stage", "Stage the root filesystem");
    if (!executable_exists("mkfs.ext4"))
        throw std::runtime_error("Image creation requires mkfs.ext4 (e2fsprogs).");
    if (!executable_exists("debugfs"))
        throw std::runtime_error("Image creation requires debugfs (e2fsprogs).");
    if (format == ImageFormat::Qcow2 && !executable_exists("qemu-img"))
        throw std::runtime_error("qcow2 output requires qemu-img.");
    const TemporaryDirectory temporary("alfs-image");
    const auto staged_rootfs = temporary.path() / "rootfs";
    copy_staged_rootfs(opts.rootfs_dir, staged_rootfs, opts.sources_dir);
    rewrite_fstab(staged_rootfs, root_uuid, esp_uuid, has_esp);
    // The image works on a copy of the build's ownership map: an in-root
    // initramfs generator may record owners, and image only holds a shared
    // lock on the build's logs.
    const auto ownership_map = temporary.path() / "ownership-map.tsv";
    {
        std::error_code copy_error;
        std::filesystem::copy_file(opts.log_dir / "ownership-map.tsv", ownership_map, copy_error);
        if (copy_error && copy_error != std::errc::no_such_file_or_directory)
            throw std::runtime_error("Unable to copy " +
                                     (opts.log_dir / "ownership-map.tsv").string() + ": " +
                                     copy_error.message());
    }
    steps.next("initramfs", "Initramfs");
    if (initramfs_path.empty() && opts.generate_initramfs)
    {
        const auto generated = staged_rootfs / "boot" / ("initramfs-" + kernel_version + ".img");
        const auto dracut = find_rootfs_executable(staged_rootfs, "dracut");
        const auto mkinitfs = find_rootfs_executable(staged_rootfs, "mkinitfs");
        if (!dracut.empty() || !mkinitfs.empty())
        {
            NamespaceJail jail(staged_rootfs, ownership_map);
            // A 32-bit system's dracut runs as a 32-bit program, like its build steps.
            jail.set_target_arch(opts.target_arch);
            const std::string command =
                !dracut.empty()
                    ? "dracut --force " + shell_quote("/boot/" + generated.filename().string()) +
                          " " + shell_quote(kernel_version)
                    : "mkinitfs -o " + shell_quote("/boot/" + generated.filename().string()) + " " +
                          shell_quote(kernel_version);
            if (jail.run_in_context(core::ExecContext::ChrootRoot, command, {}, "/") != 0)
                throw std::runtime_error("In-root initramfs generator failed.");
        }
        else
            create_newc_initramfs(staged_rootfs, kernel_version, generated, root_uuid);
        initramfs_path = generated;
    }
    else if (!initramfs_path.empty())
        initramfs_path = staged_rootfs / "boot" / initramfs_path.filename();

    steps.next("partitions", "Partition table");
    PendingOutput output(opts.output_file);
    const auto raw_image =
        format == ImageFormat::Raw ? output.path() : temporary.path() / "image.raw";
    create_sparse_file(raw_image, disk_bytes);
    std::vector<GptPartition> partitions;
    if (has_bios)
        partitions.push_back({"21686148-6449-6E6F-744E-656564454649", bios_uuid, bios_start,
                              bios_start + bios_size - 1, "BIOS boot", 0});
    if (has_esp)
        partitions.push_back({"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", esp_uuid, esp_start,
                              esp_start + esp_size - 1, "EFI System", 0});
    // Discoverable Partitions Specification: root partition of x86-64, x86, or ARM64.
    const std::string root_type = x86_64   ? "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709"
                                  : x86_32 ? "44479540-F297-41B2-9AF7-D131D5F0458A"
                                           : "B921B045-1DF0-41C3-AF44-04C6F280D3FA";
    partitions.push_back(
        {root_type, root_uuid, root_start, root_start + root_size - 1, "alfs-root", 0});
    write_gpt(raw_image, disk_bytes / kSectorBytes, disk_uuid, partitions);

    steps.next("filesystem", "Root filesystem and ownership");
    // The root file system must contain /boot/grub/grub.cfg, so it is staged
    // before mkfs.ext4 runs.
    std::ostringstream grub_menu;
    grub_menu << "search --no-floppy --fs-uuid --set=root " << fs_uuid << " || set root=(hd0,gpt"
              << root_partition_number
              << ")\n"
                 "set timeout=5\nmenuentry 'ALFS Linux' {\n"
              << "  linux /boot/" << kernel_path.filename().string()
              << " root=PARTUUID=" << root_uuid << " " << opts.kernel_cmdline << "\n";
    if (!initramfs_path.empty())
        grub_menu << "  initrd /boot/" << initramfs_path.filename().string() << "\n";
    grub_menu << "}\n";
    const auto staged_grub = staged_rootfs / "boot/grub/grub.cfg";
    std::filesystem::create_directories(staged_grub.parent_path());
    {
        std::ofstream grub(staged_grub, std::ios::trunc);
        grub << grub_menu.str();
        if (!grub)
            throw std::runtime_error("Unable to write " + staged_grub.string());
    }
    const auto root_partition = temporary.path() / "root.ext4";
    create_sparse_file(root_partition, root_size * kSectorBytes);
    if (run_process({"mkfs.ext4", "-F", "-L", "alfs-root", "-U", fs_uuid, "-d",
                     staged_rootfs.string(), root_partition.string()}) != 0)
        throw std::runtime_error("mkfs.ext4 failed to create the root partition image.");
    apply_image_ownership(staged_rootfs,
                          detail::load_rootfs_ownership(ownership_map, staged_rootfs),
                          root_partition, temporary.path());
    write_at_offset(root_partition, raw_image, root_start * kSectorBytes);
    steps.next("bootloader", "Boot loaders");
    // BIOS boot: grub-mkimage builds core.img, and alfs-next embeds it and
    // boot.img itself. grub-bios-setup/grub-install would probe the host
    // device of their directories, which fails on tmpfs and is not needed.
    if (has_bios)
    {
        std::filesystem::path grub_modules;
        for (const auto &candidate : {staged_rootfs / "usr/lib/grub/i386-pc",
                                      std::filesystem::path("/usr/lib/grub/i386-pc"),
                                      std::filesystem::path("/usr/lib64/grub/i386-pc")})
        {
            if (std::filesystem::is_regular_file(candidate / "boot.img"))
            {
                grub_modules = candidate;
                break;
            }
        }
        if (grub_modules.empty())
            throw std::runtime_error("Unable to locate the GRUB i386-pc modules and boot.img.");
        if (!executable_exists("grub-mkimage"))
            throw std::runtime_error("BIOS boot image creation requires grub-mkimage.");
        const std::string prefix =
            "(hd0,gpt" + std::to_string(root_partition_number) + ")/boot/grub";
        const auto core_image = temporary.path() / "core.img";
        if (run_process({"grub-mkimage", "-d", grub_modules.string(), "-O", "i386-pc", "-p", prefix,
                         "-o", core_image.string(), "biosdisk", "part_gpt", "ext2", "search",
                         "search_fs_uuid", "normal", "linux", "configfile"}) != 0)
            throw std::runtime_error("grub-mkimage failed to create the BIOS core image.");
        install_grub_bios(raw_image, grub_modules / "boot.img", core_image, bios_start, bios_size);
    }

    if (has_esp)
    {
        FatImageBuilder esp;
        esp.add_directory("EFI/BOOT");
        esp.add_file(kernel_path.filename().string(), kernel_path);
        if (!initramfs_path.empty())
            esp.add_file(initramfs_path.filename().string(), initramfs_path);
        const auto grub_cfg = temporary.path() / "grub.cfg";
        {
            std::ofstream grub(grub_cfg, std::ios::trunc);
            grub << grub_menu.str();
            if (!grub)
                throw std::runtime_error("Unable to write " + grub_cfg.string());
        }
        esp.add_file("EFI/BOOT/grub.cfg", grub_cfg);
        const std::string efi_name = opts.target_arch == "aarch64" ? "BOOTAA64.EFI" : "BOOTX64.EFI";
        const auto efi_path = staged_rootfs / "boot/efi/EFI/BOOT" / efi_name;
        if (std::filesystem::is_regular_file(efi_path))
            esp.add_file("EFI/BOOT/" + efi_name, efi_path);
        else if (executable_exists("grub-mkstandalone"))
        {
            const auto generated_efi = temporary.path() / efi_name;
            const std::string target = opts.target_arch == "aarch64" ? "arm64-efi" : "x86_64-efi";
            if (run_process({"grub-mkstandalone", "-O", target, "-o", generated_efi.string(),
                             "--locales=", "--fonts=", "--themes=",
                             "boot/grub/grub.cfg=" + grub_cfg.string()}) != 0)
                throw std::runtime_error("grub-mkstandalone failed to create an EFI loader.");
            esp.add_file("EFI/BOOT/" + efi_name, generated_efi);
        }
        else
            throw std::runtime_error(
                "UEFI boot requires an existing EFI loader or grub-mkstandalone.");
        // The volume serial number is derived from the image seed so rebuilds are stable.
        const std::uint32_t volume_id = static_cast<std::uint32_t>(
            std::stoul(stable_uuid(seed, "esp-fat").substr(0, 8), nullptr, 16));
        esp.write(raw_image, esp_start * kSectorBytes, esp_size * kSectorBytes, "ALFS-EFI",
                  volume_id);
    }

    if (format == ImageFormat::Qcow2)
    {
        steps.next("qcow2", "Convert to qcow2");
        // qemu-img creates its output itself, so do not hand it our reserved file.
        output.release_path();
        const int converted = run_process({"qemu-img", "convert", "-f", "raw", "-O", "qcow2",
                                           raw_image.string(), output.path().string()});
        output.adopt_path(); // also owns a partial output when conversion failed
        if (converted != 0)
            throw std::runtime_error("qemu-img failed to convert the raw image to qcow2.");
    }
    output.commit();
}
} // namespace alfs::runner
