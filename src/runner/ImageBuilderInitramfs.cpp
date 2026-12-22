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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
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
/// @brief Writes a newc CPIO archive entry by entry.
///
/// @details Counts the bytes it writes for the four-byte padding instead of
/// reading tellp(), which is -1 once a write failed (a full disk) and would
/// loop forever; the stream state is checked after every entry and after
/// close().
class NewcWriter
{
public:
    /// @brief Creates (or truncates) the archive.
    /// @param output_file Destination CPIO file.
    /// @throws std::runtime_error If the file cannot be created.
    explicit NewcWriter(const std::filesystem::path &output_file)
        : output_(output_file, std::ios::binary | std::ios::trunc)
    {
        if (!output_)
            throw std::runtime_error("Unable to create CPIO initramfs archive.");
    }

    /// @brief Serializes a tree entry with newc metadata and aligned contents.
    /// @param path Filesystem entry whose metadata and data are written.
    /// @param name Relative archive pathname without a leading slash.
    /// @throws std::runtime_error If the entry is a special file, or it cannot be read or
    ///         written.
    void write_entry(const std::filesystem::path &path, std::string_view name)
    {
        const auto status = std::filesystem::symlink_status(path);
        const bool symlink = std::filesystem::is_symlink(status);
        const bool directory = std::filesystem::is_directory(status);
        std::string data;
        std::uint32_t mode = directory ? 0040755U : 0100644U;
        if (symlink)
        {
            mode = 0120777U;
            data = std::filesystem::read_symlink(path).string();
        }
        else if (!directory)
        {
            if (!std::filesystem::is_regular_file(status))
                throw std::runtime_error("The initramfs tree holds a special file: " +
                                         path.string());
            std::ifstream file(path, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(file), {});
            if (!file && !file.eof())
                throw std::runtime_error("Unable to read " + path.string() + " for the initramfs.");
            if ((status.permissions() & std::filesystem::perms::owner_exec) !=
                std::filesystem::perms::none)
                mode = 0100755U;
        }
        const auto namesize = static_cast<std::uint32_t>(name.size() + 1);
        put("070701");
        field(inode_++);
        field(mode);
        field(0);
        field(0);
        field(1);
        field(0);
        field(static_cast<std::uint32_t>(data.size()));
        field(0);
        field(0);
        field(0);
        field(0);
        field(namesize);
        field(0);
        put(name);
        put(std::string_view("\0", 1));
        pad();
        put(data);
        pad();
        if (!output_)
            throw std::runtime_error("Unable to write the CPIO initramfs archive.");
    }

    /// @brief Writes the trailer entry and closes the archive.
    /// @throws std::runtime_error If the archive cannot be finished.
    void finish()
    {
        const std::string_view trailer = "TRAILER!!!";
        put("070701");
        field(inode_);
        for (int index = 0; index < 10; ++index)
            field(0);
        field(static_cast<std::uint32_t>(trailer.size() + 1));
        field(0);
        put(trailer);
        put(std::string_view("\0", 1));
        pad();
        output_.close();
        if (!output_)
            throw std::runtime_error("Unable to finish CPIO initramfs archive.");
    }

private:
    /// @brief Writes bytes and counts them; the stream state is checked by the callers.
    /// @param bytes Bytes to append.
    /// @throws None.
    void put(std::string_view bytes)
    {
        output_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        written_ += bytes.size();
    }

    /// @brief Pads with NUL bytes to the next four-byte boundary.
    /// @throws None.
    void pad()
    {
        static constexpr std::string_view kZeros("\0\0\0", 3);
        put(kZeros.substr(0, (4 - written_ % 4) % 4));
    }

    /// @brief Writes one header field as eight hexadecimal digits.
    /// @param value Field value.
    /// @throws None.
    void field(std::uint32_t value)
    {
        std::array<char, 9> digits{};
        static_cast<void>(std::snprintf(digits.data(), digits.size(), "%08x", value));
        put(std::string_view(digits.data(), 8));
    }

    /// @brief The archive being written.
    std::ofstream output_;
    /// @brief Inode number of the next entry.
    std::uint32_t inode_ = 1;
    /// @brief Bytes written so far, for the padding.
    std::uint64_t written_ = 0;
};

/// @brief Writes a newc archive of every file in a directory tree.
/// @param tree Root tree to archive.
/// @param output_file Destination CPIO file.
/// @throws std::runtime_error If an entry cannot be read or written.
void write_newc(const std::filesystem::path &tree, const std::filesystem::path &output_file)
{
    NewcWriter writer(output_file);
    for (std::filesystem::recursive_directory_iterator it(tree), end; it != end; ++it)
        writer.write_entry(it->path(), it->path().lexically_relative(tree).generic_string());
    writer.write_entry(tree, ".");
    writer.finish();
}

/// @brief Resolves a path inside a root filesystem the way the target system would.
///
/// @details Symbolic links are followed component by component, and absolute
/// link targets start again at @p rootfs instead of the host root, so
/// `/usr/bin/sh -> /bin/bash` or `/lib -> usr/lib` lead to the target's files.
///
/// @param rootfs Target root filesystem.
/// @param path Absolute or rootfs-relative path in the target.
/// @return The rootfs-relative path of the final entry, or nothing when a
///         component is missing or the links loop.
/// @throws None.
std::optional<std::filesystem::path> resolve_in_root(const std::filesystem::path &rootfs,
                                                     const std::filesystem::path &path)
{
    std::vector<std::string> pending;
    for (const auto &component : path.relative_path())
        pending.push_back(component.string());
    std::ranges::reverse(pending);
    std::filesystem::path resolved;
    int links = 0;
    while (!pending.empty())
    {
        const std::string component = pending.back();
        pending.pop_back();
        if (component.empty() || component == ".")
            continue;
        if (component == "..")
        {
            resolved = resolved.parent_path();
            continue;
        }
        const auto candidate = resolved / component;
        struct stat info{};
        if (::lstat((rootfs / candidate).c_str(), &info) != 0)
            return std::nullopt;
        if (!S_ISLNK(info.st_mode))
        {
            resolved = candidate;
            continue;
        }
        if (++links > 40)
            return std::nullopt;
        std::error_code error;
        const auto target = std::filesystem::read_symlink(rootfs / candidate, error);
        if (error)
            return std::nullopt;
        if (target.is_absolute())
            resolved.clear();
        std::vector<std::string> expanded;
        for (const auto &part : target.relative_path())
            expanded.push_back(part.string());
        for (const auto &entry : std::ranges::reverse_view(expanded))
            pending.push_back(entry);
    }
    return resolved;
}

/// @brief Finds a regular, executable file in the command directories of a root filesystem.
/// @param rootfs Target root filesystem.
/// @param name Executable basename.
/// @return Its rootfs-relative path after resolving links, or nothing.
/// @throws None.
std::optional<std::filesystem::path> find_rootfs_command(const std::filesystem::path &rootfs,
                                                         std::string_view name)
{
    for (const char *directory : {"bin", "sbin", "usr/bin", "usr/sbin"})
    {
        const auto resolved = resolve_in_root(rootfs, std::filesystem::path(directory) / name);
        if (!resolved)
            continue;
        struct stat info{};
        if (::stat((rootfs / *resolved).c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            (info.st_mode & 0111U) != 0)
            return resolved;
    }
    return std::nullopt;
}

/// @brief Dynamic-linking needs of one ELF file.
struct ElfNeeds
{
    /// @brief Program interpreter (PT_INTERP), such as /lib64/ld-linux-x86-64.so.2.
    std::string interpreter;
    /// @brief DT_NEEDED library names.
    std::vector<std::string> libraries;
};

/// @brief Reads the interpreter and DT_NEEDED entries of a little-endian ELF file.
/// @param file ELF executable or shared object.
/// @return Its needs; empty for a static binary, a script, or anything that is not ELF.
/// @throws None.
ElfNeeds read_elf_needs(const std::filesystem::path &file)
{
    ElfNeeds needs;
    std::ifstream input(file, std::ios::binary);
    const std::string data((std::istreambuf_iterator<char>(input)), {});
    if (data.size() < 64 ||
        !data.starts_with("\x7f"
                          "ELF") ||
        data[5] != 1)
        return needs;
    const bool wide = data[4] == 2;
    const auto read = [&](std::uint64_t offset, std::size_t size) -> std::optional<std::uint64_t>
    {
        if (offset > data.size() || size > data.size() - offset)
            return std::nullopt;
        std::uint64_t value = 0;
        for (std::size_t index = size; index-- > 0;)
            value = (value << 8) | static_cast<unsigned char>(data[offset + index]);
        return value;
    };
    const std::size_t word = wide ? 8 : 4;
    const auto phoff = read(wide ? 0x20 : 0x1C, word);
    const auto phentsize = read(wide ? 0x36 : 0x2A, 2);
    const auto phnum = read(wide ? 0x38 : 0x2C, 2);
    if (!phoff || !phentsize || !phnum)
        return needs;
    struct Segment
    {
        std::uint64_t type, offset, vaddr, filesz;
    };
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < *phnum; ++index)
    {
        const std::uint64_t base = *phoff + index * *phentsize;
        const auto type = read(base, 4);
        const auto offset = read(base + (wide ? 0x08 : 0x04), word);
        const auto vaddr = read(base + (wide ? 0x10 : 0x08), word);
        const auto filesz = read(base + (wide ? 0x20 : 0x10), word);
        if (!type || !offset || !vaddr || !filesz)
            return needs;
        segments.push_back({*type, *offset, *vaddr, *filesz});
    }
    const auto c_string = [&](std::uint64_t offset)
    {
        if (offset >= data.size())
            return std::string{};
        const auto end = data.find('\0', offset);
        return data.substr(offset, end == std::string::npos ? std::string::npos : end - offset);
    };
    const auto file_offset = [&](std::uint64_t address) -> std::optional<std::uint64_t>
    {
        for (const Segment &segment : segments)
            if (segment.type == 1 && address >= segment.vaddr &&
                address - segment.vaddr < segment.filesz)
                return segment.offset + (address - segment.vaddr);
        return std::nullopt;
    };
    for (const Segment &segment : segments)
    {
        if (segment.type == 3)
            needs.interpreter = c_string(segment.offset);
        if (segment.type != 2)
            continue;
        std::vector<std::uint64_t> needed;
        std::optional<std::uint64_t> strtab;
        for (std::uint64_t entry = segment.offset;
             entry + 2 * word <= segment.offset + segment.filesz; entry += 2 * word)
        {
            const auto tag = read(entry, word);
            const auto value = read(entry + word, word);
            if (!tag || !value || *tag == 0)
                break;
            if (*tag == 1)
                needed.push_back(*value);
            else if (*tag == 5)
                strtab = file_offset(*value);
        }
        if (strtab)
            for (const std::uint64_t name : needed)
                if (const std::string library = c_string(*strtab + name);
                    !library.empty() && library.find('/') == std::string::npos)
                    needs.libraries.push_back(library);
    }
    return needs;
}

/// @brief Copies a target file into the initramfs tree as a regular file.
/// @param source Host path of the file.
/// @param destination Path in the initramfs tree.
/// @throws std::filesystem::filesystem_error If the file cannot be copied.
void copy_into_tree(const std::filesystem::path &source, const std::filesystem::path &destination)
{
    std::filesystem::create_directories(destination.parent_path());
    std::filesystem::copy_file(source, destination,
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::permissions(
        destination, std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                         std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                         std::filesystem::perms::others_exec);
}

/// @brief Copies the shared libraries the initramfs programs need, and nothing else.
///
/// @details Follows the program interpreter and DT_NEEDED entries from the
/// copied commands through every library they pull in. Libraries land in
/// `/lib`, and `/lib64`, `/usr/lib`, and `/usr/lib64` link to it, so both the
/// interpreter path and the loader's default search find them without an
/// ld.so cache.
///
/// @param rootfs Target root filesystem containing the libraries.
/// @param tree Initramfs tree whose `/bin` programs are inspected.
/// @throws std::runtime_error If a needed library cannot be found in @p rootfs.
void copy_runtime_libraries(const std::filesystem::path &rootfs, const std::filesystem::path &tree)
{
    std::filesystem::create_directories(tree / "lib");
    std::filesystem::create_directories(tree / "usr");
    for (const auto &[link, target] : {std::pair{"lib64", "lib"}, std::pair{"usr/lib", "../lib"},
                                       std::pair{"usr/lib64", "../lib"}})
        std::filesystem::create_symlink(target, tree / link);
    std::vector<std::filesystem::path> pending;
    for (const auto &entry : std::filesystem::directory_iterator(tree / "bin"))
        if (entry.is_regular_file() && !entry.is_symlink())
            pending.push_back(entry.path());
    std::set<std::string> copied;
    while (!pending.empty())
    {
        const auto file = pending.back();
        pending.pop_back();
        const ElfNeeds needs = read_elf_needs(file);
        if (!needs.interpreter.empty() && copied.insert(needs.interpreter).second)
        {
            const auto source = resolve_in_root(rootfs, needs.interpreter);
            if (!source || !std::filesystem::is_regular_file(rootfs / *source))
                throw std::runtime_error("The initramfs needs the program interpreter " +
                                         needs.interpreter + ", which the rootfs lacks.");
            const auto destination =
                tree / "lib" / std::filesystem::path(needs.interpreter).filename();
            copy_into_tree(rootfs / *source, destination);
        }
        for (const std::string &library : needs.libraries)
        {
            if (!copied.insert(library).second)
                continue;
            std::optional<std::filesystem::path> source;
            for (const char *directory : {"lib", "lib64", "usr/lib", "usr/lib64"})
            {
                source = resolve_in_root(rootfs, std::filesystem::path(directory) / library);
                if (source && std::filesystem::is_regular_file(rootfs / *source))
                    break;
                source.reset();
            }
            if (!source)
                throw std::runtime_error("The initramfs needs " + library + " (for " +
                                         file.filename().string() +
                                         "), which the rootfs does not have in /lib or /usr/lib.");
            const auto destination = tree / "lib" / library;
            copy_into_tree(rootfs / *source, destination);
            pending.push_back(destination);
        }
    }
}

/// @brief Copies an available utility into the initramfs command directory.
/// @param rootfs Root filesystem supplying candidate utility binaries.
/// @param name Utility basename.
/// @param bin_dir Initramfs /bin directory.
/// @return Whether the utility was found.
/// @throws std::filesystem::filesystem_error If a found utility cannot be copied.
bool copy_utility(const std::filesystem::path &rootfs, std::string_view name,
                  const std::filesystem::path &bin_dir)
{
    const auto found = find_rootfs_command(rootfs, name);
    if (!found)
        return false;
    copy_into_tree(rootfs / *found, bin_dir / name);
    return true;
}

/// @brief Copies the programs the init script runs into the initramfs `/bin`.
///
/// @details A busybox in the rootfs provides all of them through links;
/// otherwise each is copied on its own, and only `modprobe` may be missing.
///
/// @param rootfs Root filesystem supplying the programs.
/// @param bin_dir Initramfs `/bin` directory.
/// @throws std::runtime_error If a required program is missing from @p rootfs.
void copy_initramfs_utilities(const std::filesystem::path &rootfs,
                              const std::filesystem::path &bin_dir)
{
    constexpr std::array kUtilities{"sh", "mount", "switch_root", "blkid", "sleep", "modprobe"};
    const bool busybox = copy_utility(rootfs, "busybox", bin_dir);
    for (const char *utility : kUtilities)
    {
        if (busybox)
            std::filesystem::create_symlink("busybox", bin_dir / utility);
        else if (!copy_utility(rootfs, utility, bin_dir) && utility != std::string_view("modprobe"))
            throw std::runtime_error(std::string("The fallback initramfs needs ") + utility +
                                     ", which the rootfs does not have.");
    }
}

/// @brief Tells whether an entry of a kernel's module tree belongs in the fallback initramfs.
///
/// @details The top-level indexes and the storage, USB storage, library,
/// crypto, and root file system drivers.
///
/// @param relative Path below `/lib/modules/<version>`.
/// @return True when the entry is copied (if it is a regular file).
/// @throws std::bad_alloc If a path string cannot be built.
bool is_initramfs_module(const std::filesystem::path &relative)
{
    // Every top-level index (modules.dep.bin, modules.alias.bin,
    // modules.builtin, ...): kmod's modprobe reads the binary ones.
    const bool index =
        !relative.has_parent_path() && relative.filename().string().starts_with("modules.");
    const bool wanted = index || relative.generic_string().starts_with("kernel/drivers/ata/") ||
                        relative.generic_string().starts_with("kernel/drivers/nvme/") ||
                        relative.generic_string().starts_with("kernel/drivers/scsi/") ||
                        relative.generic_string().starts_with("kernel/drivers/virtio/") ||
                        relative.generic_string().starts_with("kernel/drivers/block/") ||
                        relative.generic_string().starts_with("kernel/drivers/usb/storage/") ||
                        relative.generic_string().starts_with("kernel/drivers/usb/host/") ||
                        relative.generic_string().starts_with("kernel/drivers/usb/core/") ||
                        relative.generic_string().starts_with("kernel/lib/") ||
                        relative.generic_string().starts_with("kernel/crypto/") ||
                        relative.generic_string().starts_with("kernel/fs/ext4/") ||
                        relative.generic_string().starts_with("kernel/fs/btrfs/") ||
                        relative.generic_string().starts_with("kernel/fs/xfs/") ||
                        relative.generic_string().starts_with("kernel/fs/jbd2/") ||
                        relative.generic_string().starts_with("kernel/fs/mbcache/") ||
                        relative.generic_string().starts_with("kernel/fs/crc16/");
    return wanted;
}

/// @brief Copies the kernel modules the fallback initramfs may load, with their indexes.
/// @param rootfs Root filesystem holding `/lib/modules/<version>`.
/// @param kernel_version Kernel release whose modules are copied; nothing is copied when the
///        rootfs has no module directory for it.
/// @param tree Initramfs tree.
/// @throws std::filesystem::filesystem_error If a module cannot be copied.
void copy_initramfs_modules(const std::filesystem::path &rootfs, std::string_view kernel_version,
                            const std::filesystem::path &tree)
{
    const auto modules = rootfs / "lib/modules" / kernel_version;
    const auto staged_modules = tree / "lib/modules" / kernel_version;
    if (std::filesystem::is_directory(modules))
    {
        std::filesystem::create_directories(staged_modules);
        for (const auto &entry : std::filesystem::recursive_directory_iterator(modules))
        {
            const auto relative = entry.path().lexically_relative(modules);
            if (is_initramfs_module(relative) && entry.is_regular_file())
            {
                const auto target = staged_modules / relative;
                std::filesystem::create_directories(target.parent_path());
                std::filesystem::copy_file(entry.path(), target,
                                           std::filesystem::copy_options::overwrite_existing);
            }
        }
    }
}

/// @brief Writes the fallback initramfs `/init`, which mounts the root partition and switches
///        to it.
///
/// @details The script loads the storage and file system modules, waits up
/// to 30 seconds for the partition, and runs a shell when none appears or it
/// cannot be mounted.
///
/// @param tree Initramfs tree.
/// @param root_partuuid PARTUUID of the root partition.
/// @throws std::runtime_error If the script cannot be written.
/// @throws std::filesystem::filesystem_error If the script cannot be made executable.
void write_init_script(const std::filesystem::path &tree, std::string_view root_partuuid)
{
    const auto init = tree / "init";
    std::ofstream script(init);
    script
        << "#!/bin/sh\n"
           "mount -t proc proc /proc\nmount -t sysfs sysfs /sys\nmount -t devtmpfs devtmpfs "
           "/dev 2>/dev/null || true\n"
           "modprobe ahci 2>/dev/null || true\nmodprobe ata_piix 2>/dev/null || true\n"
           "modprobe sd_mod 2>/dev/null || true\nmodprobe nvme 2>/dev/null || true\n"
           "modprobe virtio_pci 2>/dev/null || true\nmodprobe virtio_blk 2>/dev/null || true\n"
           "modprobe virtio_scsi 2>/dev/null || true\nmodprobe xhci_pci 2>/dev/null || true\n"
           "modprobe usb_storage 2>/dev/null || true\nmodprobe ext4 2>/dev/null || true\n"
           "modprobe jbd2 2>/dev/null || true\nmodprobe mbcache 2>/dev/null || true\n"
           "modprobe crc16 2>/dev/null || true\n"
           "ROOT='"
        << root_partuuid
        << "'\n"
           "# USB and NVMe disks may appear a few seconds after the modules load.\n"
           "tries=0\n"
           "while :; do\n"
           "  DEV=$(blkid -t PARTUUID=$ROOT -o device 2>/dev/null)\n"
           "  [ -n \"$DEV\" ] && break\n"
           "  tries=$((tries + 1))\n"
           "  [ $tries -lt 30 ] || { echo \"init: no partition with PARTUUID $ROOT\"; exec sh; }\n"
           "  sleep 1\n"
           "done\n"
           "mount -o rw \"$DEV\" /newroot || exec sh\n"
           "exec switch_root /newroot /sbin/init\n";
    script.close();
    if (!script)
        throw std::runtime_error("Unable to write the initramfs init script.");
    std::filesystem::permissions(init,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add);
}
} // namespace

namespace detail
{
std::filesystem::path find_rootfs_executable(const std::filesystem::path &rootfs,
                                             std::string_view name)
{
    const auto found = find_rootfs_command(rootfs, name);
    return found ? rootfs / *found : std::filesystem::path{};
}
} // namespace detail

/// @brief Writes an uncompressed newc archive for structural validation and reuse.
/// @param tree Root tree to archive.
/// @param output_file Destination CPIO file.
/// @return None.
/// @throws std::runtime_error If an entry cannot be read or written.
void ImageBuilder::write_newc_archive(const std::filesystem::path &tree,
                                      const std::filesystem::path &output_file)
{
    write_newc(tree, output_file);
}

/// @brief Builds a minimal compressed initramfs from rootfs utilities and modules.
/// @param rootfs Root filesystem supplying commands and kernel modules.
/// @param kernel_version Kernel release used to select module files.
/// @param output_file Destination for the generated compressed archive.
/// @param root_partuuid PARTUUID the init script must mount as root.
/// @return None.
/// @throws std::runtime_error If files cannot be staged or written.
void ImageBuilder::create_newc_initramfs(const std::filesystem::path &rootfs,
                                         std::string_view kernel_version,
                                         const std::filesystem::path &output_file,
                                         std::string_view root_partuuid)
{
    const TemporaryDirectory temporary("alfs-initramfs");
    const auto tree = temporary.path() / "tree";
    const auto bin_dir = tree / "bin";
    std::filesystem::create_directories(bin_dir);
    // The kernel mounts nothing for init: these are its mount points.
    for (const char *directory : {"dev", "proc", "sys", "run", "newroot"})
        std::filesystem::create_directories(tree / directory);
    std::filesystem::create_symlink("bin", tree / "sbin");
    copy_initramfs_utilities(rootfs, bin_dir);
    copy_runtime_libraries(rootfs, tree);
    copy_initramfs_modules(rootfs, kernel_version, tree);
    write_init_script(tree, root_partuuid);
    const auto raw_archive = temporary.path() / "initramfs.cpio";
    write_newc(tree, raw_archive);
    if (!output_file.parent_path().empty())
        std::filesystem::create_directories(output_file.parent_path());
    // zstd-compressed initramfs images need Linux 5.9 or newer on the target.
    compress_file_zstd(raw_archive, output_file);
}
} // namespace alfs::runner
