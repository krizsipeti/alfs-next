#include "alfs/runner/ImageBuilder.hpp"

#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/OwnershipMap.hpp"
#include "alfs/runner/PendingFile.hpp"
#include "alfs/runner/RootfsDeploy.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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

namespace
{
/// @brief Working files of one image build.
struct ImageFiles
{
    /// @brief Private temporary directory of the build.
    std::filesystem::path work_dir;
    /// @brief Copy of the rootfs that the root file system is made from.
    std::filesystem::path staged_rootfs;
    /// @brief Raw disk image: the reserved output file, or a file converted to qcow2.
    std::filesystem::path raw_image;
};

/// @brief Refuses to start an image without the host programs every image needs.
///
/// @param format Output format; qcow2 also needs `qemu-img`.
/// @return None.
/// @throws std::runtime_error If `mkfs.ext4`, `debugfs`, or for qcow2 `qemu-img` is missing.
void require_image_tools(ImageFormat format)
{
    if (!executable_exists("mkfs.ext4"))
        throw std::runtime_error("Image creation requires mkfs.ext4 (e2fsprogs).");
    if (!executable_exists("debugfs"))
        throw std::runtime_error("Image creation requires debugfs (e2fsprogs).");
    if (format == ImageFormat::Qcow2 && !executable_exists("qemu-img"))
        throw std::runtime_error("qcow2 output requires qemu-img.");
}

/// @brief Gives the staged rootfs the ownership map of a build made before alfs-next kept the
/// map in the rootfs.
///
/// @details The staged copy carries the rootfs's own map, which an in-root initramfs generator
/// records into, so `image` never writes the build's map under its shared lock. A rootfs built
/// before then has its map in the build's logs directory: a copy goes into the staged rootfs
/// (the check of require_ownership_logs() ran before staging).
///
/// @param log_dir Logs directory of the build; empty reads no map.
/// @param staged_rootfs The image's private copy of the rootfs.
/// @return None.
/// @throws std::runtime_error If the map cannot be looked up or copied.
void seed_staged_ownership_map(const std::filesystem::path &log_dir,
                               const std::filesystem::path &staged_rootfs)
{
    if (log_dir.empty() || has_ownership_map(staged_rootfs))
        return;
    const std::filesystem::path legacy = log_dir / kLegacyOwnershipMapName;
    std::error_code error;
    if (std::filesystem::symlink_status(legacy, error).type() ==
        std::filesystem::file_type::not_found)
        return;
    core::copy_file_atomically(legacy, staged_rootfs / kOwnershipMapPath, staged_rootfs,
                               S_IRUSR | S_IWUSR);
}

/// @brief Provides the image's initramfs inside the staged root filesystem.
///
/// @details Without an initramfs in the rootfs and with `generate_initramfs`, the staged
/// rootfs's dracut or mkinitfs makes one in a ChrootRoot sandbox (recording owners into the
/// staged rootfs's ownership map), else ImageBuilder::create_newc_initramfs() builds one
/// rootlessly.
///
/// @param opts Image options: `generate_initramfs` and the target architecture.
/// @param files Staged rootfs.
/// @param boot_files Kernel release and the initramfs found in the build's rootfs.
/// @param root_uuid Root partition identifier, which a rootless initramfs mounts.
/// @return The initramfs inside the staged rootfs, or an empty path without one.
/// @throws std::runtime_error If generating the initramfs fails.
std::filesystem::path stage_initramfs(const ImageBuildOptions &opts, const ImageFiles &files,
                                      const BootFiles &boot_files, const std::string &root_uuid)
{
    const auto &staged_rootfs = files.staged_rootfs;
    const auto &kernel_version = boot_files.kernel_version;
    if (boot_files.initramfs.empty() && opts.generate_initramfs)
    {
        const auto generated = staged_rootfs / "boot" / ("initramfs-" + kernel_version + ".img");
        const auto dracut = find_rootfs_executable(staged_rootfs, "dracut");
        const auto mkinitfs = find_rootfs_executable(staged_rootfs, "mkinitfs");
        if (!dracut.empty() || !mkinitfs.empty())
        {
            NamespaceJail jail(staged_rootfs, OwnershipRecording::Rootfs);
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
            ImageBuilder::create_newc_initramfs(staged_rootfs, kernel_version, generated,
                                                root_uuid);
        return generated;
    }
    if (!boot_files.initramfs.empty())
        return staged_rootfs / "boot" / boot_files.initramfs.filename();
    return {};
}

/// @brief Lists the image's GPT partitions: BIOS boot and EFI system when present, then root.
///
/// @details The root partition gets the Discoverable Partitions Specification type of its
/// architecture.
///
/// @param layout Image layout.
/// @return The partitions in table order.
/// @throws None.
std::vector<GptPartition> image_partitions(const ImageLayout &layout)
{
    std::vector<GptPartition> partitions;
    if (layout.boot.has_bios)
        partitions.push_back({"21686148-6449-6E6F-744E-656564454649", layout.bios_uuid,
                              layout.bios_start, layout.bios_start + layout.bios_size - 1,
                              "BIOS boot", 0});
    if (layout.boot.has_esp)
        partitions.push_back({"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", layout.esp_uuid,
                              layout.esp_start, layout.esp_start + layout.esp_size - 1,
                              "EFI System", 0});
    // Discoverable Partitions Specification: root partition of x86-64, x86, or ARM64.
    const std::string root_type = layout.boot.x86_64   ? "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709"
                                  : layout.boot.x86_32 ? "44479540-F297-41B2-9AF7-D131D5F0458A"
                                                       : "B921B045-1DF0-41C3-AF44-04C6F280D3FA";
    partitions.push_back({root_type, layout.root_uuid, layout.root_start,
                          layout.root_start + layout.root_size - 1, "alfs-root", 0});
    return partitions;
}

/// @brief Writes the image's GRUB menu: one entry that boots the kernel on the root partition.
///
/// @param layout Image layout: root file system and partition identifiers and the root
///        partition's number.
/// @param boot_files Kernel and staged initramfs the entry boots.
/// @param kernel_cmdline Extra kernel command line, checked to hold no line break.
/// @return The `grub.cfg` text.
/// @throws None.
std::string grub_menu_text(const ImageLayout &layout, const BootFiles &boot_files,
                           const std::string &kernel_cmdline)
{
    std::ostringstream grub_menu;
    grub_menu << "search --no-floppy --fs-uuid --set=root " << layout.fs_uuid
              << " || set root=(hd0,gpt" << layout.root_partition_number
              << ")\n"
                 "set timeout=5\nmenuentry 'ALFS Linux' {\n"
              << "  linux /boot/" << boot_files.kernel.filename().string()
              << " root=PARTUUID=" << layout.root_uuid << " " << kernel_cmdline << "\n";
    if (!boot_files.initramfs.empty())
        grub_menu << "  initrd /boot/" << boot_files.initramfs.filename().string() << "\n";
    grub_menu << "}\n";
    return grub_menu.str();
}

/// @brief Makes the root file system with its owners and writes it into the raw image.
///
/// @details The root file system must contain `/boot/grub/grub.cfg`, so it is staged before
/// mkfs.ext4 makes the file system from the staged rootfs; debugfs then sets the owners.
///
/// @param files Working directory, staged rootfs, ownership map copy, and raw image.
/// @param layout Image layout: root file system identifier and root partition.
/// @param grub_menu Text of `grub.cfg`.
/// @return None.
/// @throws std::runtime_error If `grub.cfg` cannot be written or mkfs.ext4, debugfs, or the
///         copy into the image fails.
void write_root_filesystem(const ImageFiles &files, const ImageLayout &layout,
                           const std::string &grub_menu)
{
    const auto staged_grub = files.staged_rootfs / "boot/grub/grub.cfg";
    std::filesystem::create_directories(staged_grub.parent_path());
    {
        std::ofstream grub(staged_grub, std::ios::trunc);
        grub << grub_menu;
        if (!grub)
            throw std::runtime_error("Unable to write " + staged_grub.string());
    }
    const auto root_partition = files.work_dir / "root.ext4";
    create_sparse_file(root_partition, layout.root_size * kSectorBytes);
    if (run_process({"mkfs.ext4", "-F", "-L", "alfs-root", "-U", layout.fs_uuid, "-d",
                     files.staged_rootfs.string(), root_partition.string()}) != 0)
        throw std::runtime_error("mkfs.ext4 failed to create the root partition image.");
    apply_image_ownership(files.staged_rootfs, detail::rootfs_ownership(files.staged_rootfs, {}),
                          root_partition, files.work_dir);
    write_at_offset(root_partition, files.raw_image, layout.root_start * kSectorBytes);
}

/// @brief Installs GRUB's BIOS boot loader into the raw image.
///
/// @details BIOS boot: grub-mkimage builds core.img, and alfs-next embeds it and boot.img
/// itself. grub-bios-setup/grub-install would probe the host device of their directories,
/// which fails on tmpfs and is not needed. The staged rootfs's i386-pc modules come first,
/// then the host's.
///
/// @param files Working directory, staged rootfs, and raw image.
/// @param layout Image layout: root partition number and BIOS boot partition.
/// @return None.
/// @throws std::runtime_error If the i386-pc modules or grub-mkimage are missing, or
///         grub-mkimage or the embedding fails.
void install_bios_loader(const ImageFiles &files, const ImageLayout &layout)
{
    std::filesystem::path grub_modules;
    for (const auto &candidate : {files.staged_rootfs / "usr/lib/grub/i386-pc",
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
        "(hd0,gpt" + std::to_string(layout.root_partition_number) + ")/boot/grub";
    const auto core_image = files.work_dir / "core.img";
    if (run_process({"grub-mkimage", "-d", grub_modules.string(), "-O", "i386-pc", "-p", prefix,
                     "-o", core_image.string(), "biosdisk", "part_gpt", "ext2", "search",
                     "search_fs_uuid", "normal", "linux", "configfile"}) != 0)
        throw std::runtime_error("grub-mkimage failed to create the BIOS core image.");
    install_grub_bios(files.raw_image, grub_modules / "boot.img", core_image, layout.bios_start,
                      layout.bios_size);
}

/// @brief Writes the EFI system partition: kernel, initramfs, GRUB menu, and EFI loader.
///
/// @details A loader staged at `/boot/efi/EFI/BOOT/` is used as it is, else grub-mkstandalone
/// builds one with the menu inside. The volume serial number is derived from the image seed,
/// so rebuilds are stable.
///
/// @param files Working directory, staged rootfs, and raw image.
/// @param layout Image layout: EFI system partition and seed.
/// @param boot_files Kernel and staged initramfs.
/// @param grub_menu Text of `grub.cfg`.
/// @param target_arch Target architecture; `aarch64` gets the ARM64 loader, others x86_64.
/// @return None.
/// @throws std::runtime_error If the menu cannot be written, no EFI loader is staged and
///         grub-mkstandalone is missing or fails, or the partition cannot be written.
void write_efi_partition(const ImageFiles &files, const ImageLayout &layout,
                         const BootFiles &boot_files, const std::string &grub_menu,
                         const std::string &target_arch)
{
    FatImageBuilder esp;
    esp.add_directory("EFI/BOOT");
    esp.add_file(boot_files.kernel.filename().string(), boot_files.kernel);
    if (!boot_files.initramfs.empty())
        esp.add_file(boot_files.initramfs.filename().string(), boot_files.initramfs);
    const auto grub_cfg = files.work_dir / "grub.cfg";
    {
        std::ofstream grub(grub_cfg, std::ios::trunc);
        grub << grub_menu;
        if (!grub)
            throw std::runtime_error("Unable to write " + grub_cfg.string());
    }
    esp.add_file("EFI/BOOT/grub.cfg", grub_cfg);
    const std::string efi_name = target_arch == "aarch64" ? "BOOTAA64.EFI" : "BOOTX64.EFI";
    const auto efi_path = files.staged_rootfs / "boot/efi/EFI/BOOT" / efi_name;
    if (std::filesystem::is_regular_file(efi_path))
        esp.add_file("EFI/BOOT/" + efi_name, efi_path);
    else if (executable_exists("grub-mkstandalone"))
    {
        const auto generated_efi = files.work_dir / efi_name;
        const std::string target = target_arch == "aarch64" ? "arm64-efi" : "x86_64-efi";
        if (run_process({"grub-mkstandalone", "-O", target, "-o", generated_efi.string(),
                         "--locales=", "--fonts=", "--themes=",
                         "boot/grub/grub.cfg=" + grub_cfg.string()}) != 0)
            throw std::runtime_error("grub-mkstandalone failed to create an EFI loader.");
        esp.add_file("EFI/BOOT/" + efi_name, generated_efi);
    }
    else
        throw std::runtime_error("UEFI boot requires an existing EFI loader or grub-mkstandalone.");
    // The volume serial number is derived from the image seed so rebuilds are stable.
    const std::uint32_t volume_id = static_cast<std::uint32_t>(
        std::stoul(stable_uuid(layout.seed, "esp-fat").substr(0, 8), nullptr, 16));
    esp.write(files.raw_image, layout.esp_start * kSectorBytes, layout.esp_size * kSectorBytes,
              "ALFS-EFI", volume_id);
}

/// @brief Converts the raw image into the qcow2 output file.
///
/// @param output Reserved output file. qemu-img creates the file itself, so the reservation is
///        released for the conversion and taken back afterwards, also for a partial file.
/// @param raw_image Finished raw image.
/// @return None.
/// @throws std::runtime_error If qemu-img fails.
void convert_to_qcow2(PendingOutput &output, const std::filesystem::path &raw_image)
{
    // qemu-img creates its output itself, so do not hand it our reserved file.
    output.release_path();
    const int converted = run_process({"qemu-img", "convert", "-f", "raw", "-O", "qcow2",
                                       raw_image.string(), output.path().string()});
    output.adopt_path(); // also owns a partial output when conversion failed
    if (converted != 0)
        throw std::runtime_error("qemu-img failed to convert the raw image to qcow2.");
}
} // namespace

/// @brief Stages a root filesystem and builds the requested disk layout.
/// @param plan Loaded plan supplying the target architecture and rootfs metadata.
/// @param opts Image paths, layout, boot, and dry-run options.
/// @return None.
/// @throws std::runtime_error If validation, staging, or a host tool fails, or if a rootfs
///         alfs-next built has no ownership map and the logs directory holds neither
///         `ownership-map.tsv` nor `build-state.json` (the recorded owners would be lost).
void ImageBuilder::build(const core::BuildPlan &plan, const ImageBuildOptions &opts)
{
    const ImageFormat format =
        opts.format_explicit
            ? opts.format
            : (opts.output_file.extension() == ".qcow2" ? ImageFormat::Qcow2 : opts.format);
    const ImageBoot boot = checked_image_boot(opts);
    // Before the dry run returns, so a preview also names logs that would lose the owners.
    detail::require_ownership_logs(opts.log_dir, opts.rootfs_dir);
    const ImageLayout layout = plan_image_layout(plan, opts, boot);
    BootFiles boot_files = find_boot_files(opts.rootfs_dir);
    if (opts.dry_run)
    {
        print_image_preview(opts, format, layout, boot_files);
        return;
    }

    ImageSteps steps;
    steps.next("stage", "Stage the root filesystem");
    require_image_tools(format);
    const TemporaryDirectory temporary("alfs-image");
    ImageFiles files;
    files.work_dir = temporary.path();
    files.staged_rootfs = files.work_dir / "rootfs";
    copy_staged_rootfs(opts.rootfs_dir, files.staged_rootfs, opts.sources_dir);
    rewrite_fstab(files.staged_rootfs, layout.root_uuid, layout.esp_uuid, layout.boot.has_esp);
    seed_staged_ownership_map(opts.log_dir, files.staged_rootfs);
    steps.next("initramfs", "Initramfs");
    boot_files.initramfs = stage_initramfs(opts, files, boot_files, layout.root_uuid);

    steps.next("partitions", "Partition table");
    PendingOutput output(opts.output_file);
    files.raw_image = format == ImageFormat::Raw ? output.path() : files.work_dir / "image.raw";
    create_sparse_file(files.raw_image, layout.disk_bytes);
    write_gpt(files.raw_image, layout.disk_bytes / kSectorBytes, layout.disk_uuid,
              image_partitions(layout));

    steps.next("filesystem", "Root filesystem and ownership");
    const std::string grub_menu = grub_menu_text(layout, boot_files, opts.kernel_cmdline);
    write_root_filesystem(files, layout, grub_menu);
    steps.next("bootloader", "Boot loaders");
    if (layout.boot.has_bios)
        install_bios_loader(files, layout);
    if (layout.boot.has_esp)
        write_efi_partition(files, layout, boot_files, grub_menu, opts.target_arch);
    if (format == ImageFormat::Qcow2)
    {
        steps.next("qcow2", "Convert to qcow2");
        convert_to_qcow2(output, files.raw_image);
    }
    output.commit();
}
} // namespace alfs::runner
