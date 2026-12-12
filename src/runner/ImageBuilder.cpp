#include "alfs/runner/ImageBuilder.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        constexpr std::uint64_t kSectorBytes = 512;
        constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
        constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;

        /// @brief Removes a temporary directory after the image build completes.
        class TemporaryDirectory
        {
        public:
            /// @brief Creates a unique temporary directory beneath the host temporary root.
            /// @param label Prefix used to distinguish image staging directories.
            /// @throws std::runtime_error If a directory cannot be created.
            explicit TemporaryDirectory(std::string_view label)
            {
                const auto seed = std::chrono::steady_clock::now().time_since_epoch().count();
                path_ = std::filesystem::temp_directory_path() /
                        (std::string(label) + "-" + std::to_string(seed) + "-" +
                         std::to_string(static_cast<long long>(getpid())));
                std::filesystem::create_directories(path_);
            }

            /// @brief Removes the owned temporary directory without throwing.
            /// @throws None.
            ~TemporaryDirectory()
            {
                std::error_code error;
                std::filesystem::remove_all(path_, error);
            }

            /// @brief Returns the temporary directory path.
            /// @return Directory owned by this guard.
            /// @throws None.
            const std::filesystem::path &path() const
            {
                return path_;
            }

        private:
            std::filesystem::path path_;
        };

        /// @brief Runs a host executable with explicit arguments and optional standard input.
        /// @param arguments Executable name followed by argv values.
        /// @param input Bytes to provide through standard input.
        /// @return Exit status of the child process.
        /// @throws std::runtime_error If process setup or waiting fails.
        int run_process(const std::vector<std::string> &arguments, std::string_view input = {})
        {
            int pipe_fds[2] = {-1, -1};
            if (!input.empty() && pipe(pipe_fds) != 0)
                throw std::runtime_error("Unable to create a tool input pipe.");
            const pid_t child = fork();
            if (child < 0)
                throw std::runtime_error("Unable to start host image tool.");
            if (child == 0)
            {
                if (!input.empty())
                {
                    close(pipe_fds[1]);
                    dup2(pipe_fds[0], STDIN_FILENO);
                    close(pipe_fds[0]);
                }
                std::vector<char *> argv;
                argv.reserve(arguments.size() + 1);
                for (const std::string &argument : arguments)
                    argv.push_back(const_cast<char *>(argument.c_str()));
                argv.push_back(nullptr);
                execvp(argv.front(), argv.data());
                _exit(127);
            }
            if (!input.empty())
            {
                close(pipe_fds[0]);
                std::size_t written = 0;
                while (written < input.size())
                {
                    const ssize_t count = write(pipe_fds[1], input.data() + written, input.size() - written);
                    if (count < 0)
                    {
                        close(pipe_fds[1]);
                        int ignored_status = 0;
                        waitpid(child, &ignored_status, 0);
                        throw std::runtime_error("Unable to provide input to host image tool.");
                    }
                    written += static_cast<std::size_t>(count);
                }
                close(pipe_fds[1]);
            }
            int status = 0;
            if (waitpid(child, &status, 0) < 0)
                throw std::runtime_error("Unable to wait for host image tool.");
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        }

        /// @brief Checks whether an executable can be found through the host PATH.
        /// @param name Executable name to locate.
        /// @return True when an executable file is found.
        bool executable_exists(std::string_view name)
        {
            const char *path_env = std::getenv("PATH");
            if (!path_env)
                return false;
            std::stringstream paths(path_env);
            std::string directory;
            while (std::getline(paths, directory, ':'))
            {
                if (directory.empty())
                    directory = ".";
                if (access((std::filesystem::path(directory) / name).c_str(), X_OK) == 0)
                    return true;
            }
            return false;
        }

        /// @brief Quotes one argument for a Bash command used inside NamespaceJail.
        /// @param value Untrusted or whitespace-containing command argument.
        /// @return A single-quoted shell representation.
        /// @throws None.
        std::string shell_quote(std::string_view value)
        {
            std::string result = "'";
            for (const char ch : value)
            {
                if (ch == '\'')
                    result += "'\\''";
                else
                    result.push_back(ch);
            }
            result.push_back('\'');
            return result;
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

        /// @brief Checks whether one relative path equals or descends from a directory prefix.
        /// @param path Candidate path relative to the filesystem root.
        /// @param prefix Directory to match.
        /// @return True when prefix consumes the full path or an initial path segment.
        /// @throws None.
        bool is_path_within(const std::filesystem::path &path,
                            const std::filesystem::path &prefix)
        {
            if (prefix.empty())
                return false;
            auto path_part = path.begin();
            auto prefix_part = prefix.begin();
            for (; prefix_part != prefix.end(); ++prefix_part, ++path_part)
            {
                if (path_part == path.end() || *path_part != *prefix_part)
                    return false;
            }
            return true;
        }

        /// @brief Resolves a configured sources directory to its rootfs-relative location.
        /// @param rootfs Root filesystem directory.
        /// @param sources_dir Configured source archive directory.
        /// @return Contained relative path, or empty when sources_dir is outside rootfs.
        /// @throws std::filesystem::filesystem_error If path normalization fails.
        std::filesystem::path sources_path_relative_to_root(
            const std::filesystem::path &rootfs,
            const std::filesystem::path &sources_dir)
        {
            const auto absolute_rootfs = std::filesystem::absolute(rootfs).lexically_normal();
            const auto absolute_sources = std::filesystem::absolute(sources_dir).lexically_normal();
            const auto relative = absolute_sources.lexically_relative(absolute_rootfs);
            const auto first = relative.begin();
            if (relative.empty() || relative == "." || first == relative.end() || *first == "..")
                return {};
            return relative;
        }

        /// @brief Copies rootfs entries while omitting configured sources and temporary data.
        /// @param source Source root filesystem.
        /// @param destination Staging root filesystem.
        /// @param sources_relative Configured sources directory relative to source, if contained.
        /// @throws std::runtime_error If a filesystem entry cannot be copied.
        void copy_staged_rootfs(const std::filesystem::path &source,
                                const std::filesystem::path &destination,
                                const std::filesystem::path &sources_relative)
        {
            if (!std::filesystem::is_directory(source))
                throw std::runtime_error("Root filesystem directory does not exist: " + source.string());
            std::filesystem::create_directories(destination);
            for (std::filesystem::recursive_directory_iterator it(source), end; it != end; ++it)
            {
                const auto relative = it->path().lexically_relative(source);
                const auto first = relative.begin();
                if ((first != relative.end() && (*first == "sources" || *first == "tmp")) ||
                    is_path_within(relative, sources_relative) ||
                    is_path_within(relative, "var/lib/alfs/overlay") ||
                    relative == "var/lib/alfs/lock")
                {
                    if (it->is_directory())
                        it.disable_recursion_pending();
                    continue;
                }
                const auto target = destination / relative;
                std::error_code error;
                if (it->is_symlink(error))
                {
                    const auto link_target = std::filesystem::read_symlink(it->path());
                    std::filesystem::create_directories(target.parent_path());
                    std::filesystem::create_symlink(link_target, target);
                }
                else if (it->is_directory(error))
                    std::filesystem::create_directories(target);
                else if (it->is_regular_file(error))
                {
                    std::filesystem::create_directories(target.parent_path());
                    std::filesystem::copy_file(it->path(), target,
                                               std::filesystem::copy_options::overwrite_existing);
                    std::filesystem::permissions(target, it->status().permissions(), error);
                }
            }
        }

        /// @brief Estimates copied filesystem bytes without configured sources or temporary trees.
        /// @param rootfs Root filesystem to inspect.
        /// @param sources_relative Configured sources directory relative to rootfs, if contained.
        /// @return Aggregate regular-file size in bytes.
        std::uint64_t estimate_rootfs_size(const std::filesystem::path &rootfs,
                                           const std::filesystem::path &sources_relative)
        {
            std::uint64_t total = 0;
            for (std::filesystem::recursive_directory_iterator it(rootfs), end; it != end; ++it)
            {
                const auto relative = it->path().lexically_relative(rootfs);
                const auto first = relative.begin();
                if ((first != relative.end() && (*first == "sources" || *first == "tmp")) ||
                    is_path_within(relative, sources_relative) ||
                    is_path_within(relative, "var/lib/alfs/overlay") ||
                    relative == "var/lib/alfs/lock")
                {
                    if (it->is_directory())
                        it.disable_recursion_pending();
                    continue;
                }
                if (it->is_regular_file())
                {
                    const auto size = it->file_size();
                    if (size > std::numeric_limits<std::uint64_t>::max() - total)
                        throw std::runtime_error("Rootfs size estimate overflow.");
                    total += size;
                }
            }
            return total;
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
        void write_at_offset(const std::filesystem::path &source,
                             const std::filesystem::path &destination,
                             std::uint64_t offset)
        {
            std::ifstream input(source, std::ios::binary);
            std::fstream output(destination, std::ios::binary | std::ios::in | std::ios::out);
            if (!input || !output)
                throw std::runtime_error("Unable to open image partition files for copying.");
            output.seekp(static_cast<std::streamoff>(offset));
            std::array<char, 1024 * 1024> buffer{};
            while (input)
            {
                input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto count = input.gcount();
                if (count > 0)
                    output.write(buffer.data(), count);
            }
            if (!input.eof() || !output)
                throw std::runtime_error("Unable to write partition data into the disk image.");
        }

        /// @brief Rewrites fstab with stable partition identifiers for image boot.
        /// @param rootfs Staged root filesystem.
        /// @param root_partuuid Root partition UUID.
        /// @param esp_partuuid EFI System Partition UUID when present.
        /// @param has_esp Whether the layout includes an EFI System Partition.
        /// @throws std::runtime_error If the fstab cannot be written.
        void rewrite_fstab(const std::filesystem::path &rootfs,
                           std::string_view root_partuuid,
                           std::string_view esp_partuuid,
                           bool has_esp)
        {
            const auto path = rootfs / "etc/fstab";
            std::vector<std::string> lines;
            std::ifstream input(path);
            std::string line;
            while (std::getline(input, line))
            {
                std::istringstream fields(line);
                std::string device, mountpoint;
                fields >> device >> mountpoint;
                if (mountpoint != "/" && mountpoint != "/boot/efi")
                    lines.push_back(line);
            }
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path, std::ios::trunc);
            if (!output)
                throw std::runtime_error("Unable to write staged /etc/fstab.");
            for (const auto &existing : lines)
                output << existing << '\n';
            output << "PARTUUID=" << root_partuuid << " / ext4 defaults 1 1\n";
            if (has_esp)
                output << "PARTUUID=" << esp_partuuid << " /boot/efi vfat umask=0077 0 2\n";
        }

        /// @brief Formats a numeric field in the newc CPIO header as eight hex digits.
        /// @param output Destination archive stream.
        /// @param value Unsigned header value.
        /// @return None.
        /// @throws None.
        void write_hex32(std::ostream &output, std::uint32_t value)
        {
            output << std::hex << std::setw(8) << std::setfill('0') << value << std::dec;
        }

        /// @brief Writes a newc archive of every file in a directory tree.
        /// @param tree Root tree to archive.
        /// @param output_file Destination CPIO file.
        /// @throws std::runtime_error If an entry cannot be read or written.
        void write_newc(const std::filesystem::path &tree,
                        const std::filesystem::path &output_file)
        {
            std::ofstream output(output_file, std::ios::binary | std::ios::trunc);
            if (!output)
                throw std::runtime_error("Unable to create CPIO initramfs archive.");
            std::uint32_t inode = 1;
            /// @brief Serializes a tree entry with newc metadata and aligned contents.
            /// @param path Filesystem entry whose metadata and data are written.
            /// @param name Relative archive pathname without a leading slash.
            /// @return None.
            /// @throws std::runtime_error If a filesystem entry cannot be read.
            auto write_entry = [&](const std::filesystem::path &path, std::string_view name)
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
                    std::ifstream file(path, std::ios::binary);
                    data.assign(std::istreambuf_iterator<char>(file), {});
                    if ((status.permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none)
                        mode = 0100755U;
                }
                const std::uint32_t namesize = static_cast<std::uint32_t>(name.size() + 1);
                output << "070701";
                write_hex32(output, inode++);
                write_hex32(output, mode);
                write_hex32(output, 0);
                write_hex32(output, 0);
                write_hex32(output, 1);
                write_hex32(output, 0);
                write_hex32(output, static_cast<std::uint32_t>(data.size()));
                write_hex32(output, 0);
                write_hex32(output, 0);
                write_hex32(output, 0);
                write_hex32(output, 0);
                write_hex32(output, namesize);
                write_hex32(output, 0);
                output.write(name.data(), static_cast<std::streamsize>(name.size()));
                output.put('\0');
                while (static_cast<std::streamoff>(output.tellp()) % 4 != 0)
                    output.put('\0');
                output.write(data.data(), static_cast<std::streamsize>(data.size()));
                while (static_cast<std::streamoff>(output.tellp()) % 4 != 0)
                    output.put('\0');
            };
            for (std::filesystem::recursive_directory_iterator it(tree), end; it != end; ++it)
                write_entry(it->path(), it->path().lexically_relative(tree).generic_string());
            write_entry(tree, ".");
            const std::string_view trailer = "TRAILER!!!";
            output << "070701";
            write_hex32(output, inode);
            for (int field = 0; field < 10; ++field)
                write_hex32(output, 0);
            write_hex32(output, static_cast<std::uint32_t>(trailer.size() + 1));
            write_hex32(output, 0);
            output.write(trailer.data(), static_cast<std::streamsize>(trailer.size()));
            output.put('\0');
            while (static_cast<std::streamoff>(output.tellp()) % 4 != 0)
                output.put('\0');
            if (!output)
                throw std::runtime_error("Unable to finish CPIO initramfs archive.");
        }

        /// @brief Copies an available utility into the initramfs command directory.
        /// @param rootfs Root filesystem supplying candidate utility binaries.
        /// @param name Utility basename.
        /// @param bin_dir Initramfs /bin directory.
        void copy_utility(const std::filesystem::path &rootfs,
                          std::string_view name,
                          const std::filesystem::path &bin_dir)
        {
            for (const auto &candidate : {rootfs / "bin" / name, rootfs / "usr/bin" / name,
                                          rootfs / "sbin" / name, rootfs / "usr/sbin" / name})
            {
                std::error_code error;
                if (std::filesystem::is_regular_file(candidate, error))
                {
                    std::filesystem::copy_file(candidate, bin_dir / name,
                        std::filesystem::copy_options::overwrite_existing, error);
                    if (!error)
                    {
                        std::filesystem::permissions(bin_dir / name,
                            std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                                std::filesystem::perms::others_exec,
                            std::filesystem::perm_options::add, error);
                        return;
                    }
                }
            }
        }

        /// @brief Adds shared-library objects from the target system for initramfs binaries.
        /// @param rootfs Target root filesystem containing runtime libraries.
        /// @param tree Initramfs root receiving libraries under their original paths.
        /// @throws std::runtime_error If a library entry cannot be copied.
        void copy_runtime_libraries(const std::filesystem::path &rootfs,
                                    const std::filesystem::path &tree)
        {
            for (const auto &directory : {rootfs / "lib", rootfs / "lib64", rootfs / "usr/lib"})
            {
                std::error_code error;
                if (!std::filesystem::is_directory(directory, error))
                    continue;
                for (std::filesystem::recursive_directory_iterator it(directory), end; it != end; ++it)
                {
                    const std::string name = it->path().filename().string();
                    if (name.find(".so") == std::string::npos)
                        continue;
                    const auto relative = it->path().lexically_relative(rootfs);
                    const auto destination = tree / relative;
                    std::filesystem::create_directories(destination.parent_path());
                    if (it->is_symlink())
                        std::filesystem::create_symlink(std::filesystem::read_symlink(it->path()), destination);
                    else if (it->is_regular_file())
                        std::filesystem::copy_file(it->path(), destination,
                            std::filesystem::copy_options::overwrite_existing);
                }
            }
        }

        /// @brief Locates an executable helper inside a target root filesystem.
        /// @param rootfs Target root filesystem to search.
        /// @param name Executable basename.
        /// @return Its in-root path, or an empty path when it is unavailable.
        /// @throws None.
        std::filesystem::path find_rootfs_executable(const std::filesystem::path &rootfs,
                                                      std::string_view name)
        {
            for (const auto &directory : {"bin", "sbin", "usr/bin", "usr/sbin"})
            {
                const auto candidate = rootfs / directory / name;
                if (std::filesystem::is_regular_file(candidate) && access(candidate.c_str(), X_OK) == 0)
                    return candidate;
            }
            return {};
        }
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

    /// @brief Copies a root filesystem into a staging tree while excluding transient sources.
    /// @param rootfs Source filesystem tree.
    /// @param destination Empty or existing destination staging directory.
    /// @param sources_dir Configured source directory, which may be inside rootfs.
    /// @return None.
    /// @throws std::runtime_error If a filesystem entry cannot be copied.
    void ImageBuilder::stage_rootfs(const std::filesystem::path &rootfs,
                                    const std::filesystem::path &destination,
                                    const std::filesystem::path &sources_dir)
    {
        copy_staged_rootfs(rootfs, destination,
                           sources_path_relative_to_root(rootfs, sources_dir));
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
            throw std::runtime_error("Disk size must be auto or a positive integer followed by M or G.");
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
        TemporaryDirectory temporary("alfs-initramfs");
        const auto tree = temporary.path() / "tree";
        const auto bin_dir = tree / "bin";
        std::filesystem::create_directories(bin_dir);
        for (const std::string_view utility : {"busybox", "sh", "mount", "switch_root", "blkid",
                                                "sleep", "mkdir", "mdev", "modprobe"})
            copy_utility(rootfs, utility, bin_dir);
        const auto busybox = bin_dir / "busybox";
        if (std::filesystem::is_regular_file(busybox))
        {
            for (const std::string_view applet : {"sh", "mount", "switch_root", "blkid", "sleep", "mkdir", "mdev", "modprobe"})
            {
                const auto link = bin_dir / applet;
                if (!std::filesystem::exists(link))
                    std::filesystem::create_symlink("busybox", link);
            }
        }
        copy_runtime_libraries(rootfs, tree);
        const auto modules = rootfs / "lib/modules" / kernel_version;
        const auto staged_modules = tree / "lib/modules" / kernel_version;
        if (std::filesystem::is_directory(modules))
        {
            std::filesystem::create_directories(staged_modules);
            for (const auto &entry : std::filesystem::recursive_directory_iterator(modules))
            {
                const auto relative = entry.path().lexically_relative(modules);
                const bool wanted = relative == "modules.dep" || relative == "modules.order" ||
                    relative.generic_string().starts_with("kernel/drivers/ata/") ||
                    relative.generic_string().starts_with("kernel/drivers/nvme/") ||
                    relative.generic_string().starts_with("kernel/drivers/scsi/") ||
                    relative.generic_string().starts_with("kernel/drivers/virtio/") ||
                    relative.generic_string().starts_with("kernel/drivers/block/") ||
                    relative.generic_string().starts_with("kernel/drivers/usb/storage/") ||
                    relative.generic_string().starts_with("kernel/fs/ext4/") ||
                    relative.generic_string().starts_with("kernel/fs/btrfs/") ||
                    relative.generic_string().starts_with("kernel/fs/xfs/") ||
                    relative.generic_string().starts_with("kernel/fs/jbd2/") ||
                    relative.generic_string().starts_with("kernel/fs/mbcache/") ||
                    relative.generic_string().starts_with("kernel/fs/crc16/");
                if (wanted && entry.is_regular_file())
                {
                    const auto target = staged_modules / relative;
                    std::filesystem::create_directories(target.parent_path());
                    std::filesystem::copy_file(entry.path(), target,
                        std::filesystem::copy_options::overwrite_existing);
                }
            }
        }
        const auto init = tree / "init";
        std::ofstream script(init);
        script << "#!/bin/sh\n"
                  "mount -t proc proc /proc\nmount -t sysfs sysfs /sys\nmount -t devtmpfs devtmpfs /dev 2>/dev/null || true\n"
                  "modprobe ahci 2>/dev/null || true\nmodprobe ata_piix 2>/dev/null || true\n"
                  "modprobe sd_mod 2>/dev/null || true\nmodprobe nvme 2>/dev/null || true\n"
                  "modprobe virtio_pci 2>/dev/null || true\nmodprobe virtio_blk 2>/dev/null || true\n"
                  "modprobe virtio_scsi 2>/dev/null || true\nmodprobe xhci_pci 2>/dev/null || true\n"
                  "modprobe usb_storage 2>/dev/null || true\nmodprobe ext4 2>/dev/null || true\n"
                  "modprobe jbd2 2>/dev/null || true\nmodprobe mbcache 2>/dev/null || true\n"
                  "modprobe crc16 2>/dev/null || true\n"
                  "ROOT='" << root_partuuid << "'\n"
                  "DEV=$(blkid -t PARTUUID=$ROOT -o device 2>/dev/null)\n"
                  "[ -n \"$DEV\" ] || DEV=/dev/disk/by-partuuid/$ROOT\n"
                  "mkdir -p /newroot\nmount -o rw \"$DEV\" /newroot\n"
                  "exec switch_root /newroot /sbin/init\n";
        script.close();
        std::filesystem::permissions(init,
            std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                std::filesystem::perms::others_exec,
            std::filesystem::perm_options::add);
        const auto raw_archive = temporary.path() / "initramfs.cpio";
        write_newc(tree, raw_archive);
        if (!output_file.parent_path().empty())
            std::filesystem::create_directories(output_file.parent_path());
        if (executable_exists("zstd"))
        {
            if (run_process({"zstd", "-q", "-f", raw_archive.string(), "-o", output_file.string()}) != 0)
                throw std::runtime_error("zstd failed to compress the initramfs.");
        }
        else if (executable_exists("gzip"))
        {
            if (run_process({"gzip", "-f", raw_archive.string()}) != 0)
                throw std::runtime_error("gzip failed to compress the initramfs.");
            std::filesystem::rename(raw_archive.string() + ".gz", output_file);
        }
        else
            throw std::runtime_error("Initramfs generation requires zstd or gzip on the host.");
    }

    /// @brief Stages a root filesystem and builds the requested disk layout.
    /// @param plan Loaded plan supplying the target architecture and rootfs metadata.
    /// @param opts Image paths, layout, boot, and dry-run options.
    /// @return None.
    /// @throws std::runtime_error If validation, staging, or a host tool fails.
    void ImageBuilder::build(const core::BuildPlan &plan, const ImageBuildOptions &opts) const
    {
        const ImageFormat format = opts.format_explicit ? opts.format :
            (opts.output_file.extension() == ".qcow2" ? ImageFormat::Qcow2 : opts.format);
        const bool x86_64 = opts.target_arch == "x86_64" || opts.target_arch == "x86-64";
        const bool has_bios = x86_64 && (opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Bios);
        const bool has_esp = opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Uefi;
        if (opts.root_fstype != "ext4")
            throw std::runtime_error("ImageBuilder currently supports ext4 root filesystems only.");
        if (opts.target_arch != "x86_64" && opts.target_arch != "x86-64" && opts.target_arch != "aarch64")
            throw std::runtime_error("ImageBuilder supports x86_64 and aarch64 targets only.");
        if (opts.boot_mode == BootMode::Bios && !x86_64)
            throw std::runtime_error("Legacy BIOS boot is available only for x86_64 images.");
        if (opts.esp_size_mb < 32)
            throw std::runtime_error("ESP size must be at least 32 MiB.");
        if (opts.kernel_cmdline.find_first_of("\r\n") != std::string::npos || opts.kernel_cmdline.find('\0') != std::string::npos)
            throw std::runtime_error("Kernel command line must not contain newline or NUL characters.");
        const auto excluded_sources = sources_path_relative_to_root(opts.rootfs_dir, opts.sources_dir);
        const std::uint64_t requested_size = parse_disk_size_bytes(opts.disk_size);
        const std::string seed = std::filesystem::absolute(opts.output_file).lexically_normal().string() + plan.distro_name;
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
            std::sort(boot_entries.begin(), boot_entries.end());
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
            std::sort(module_versions.begin(), module_versions.end());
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
                      << "[IMAGE] Boot mode: " << (opts.boot_mode == BootMode::Hybrid ? "hybrid" : opts.boot_mode == BootMode::Uefi ? "uefi" : "bios") << "\n"
                      << "[IMAGE] Size: " << disk_bytes << " bytes\n"
                      << "[IMAGE] BIOS partition: " << (has_bios ? "start=" + std::to_string(bios_start) + ", size=" + std::to_string(bios_size) + " sectors, PARTUUID=" + bios_uuid : "none") << "\n"
                      << "[IMAGE] ESP partition: " << (has_esp ? "start=" + std::to_string(esp_start) + ", size=" + std::to_string(esp_size) + " sectors, PARTUUID=" + esp_uuid : "none") << "\n"
                      << "[IMAGE] Root partition: start=" << root_start << ", size=" << root_size << " sectors, PARTUUID=" << root_uuid << ", UUID=" << fs_uuid << "\n"
                      << "[IMAGE] Initramfs: " << (initramfs_path.empty() && opts.generate_initramfs
                          ? (!find_rootfs_executable(opts.rootfs_dir, "dracut").empty() ||
                             !find_rootfs_executable(opts.rootfs_dir, "mkinitfs").empty()
                                 ? "generate in ChrootRoot context" : "generate rootlessly with newc + compression")
                          : initramfs_path.empty() ? "disabled" : initramfs_path.string()) << "\n"
                      << "[IMAGE] Planned tools: sfdisk mkfs.ext4" << (has_esp ? " mkfs.vfat mtools grub-mkstandalone" : "") << (has_bios ? " grub-mkimage grub-bios-setup (or grub-install fallback)" : "") << "\n";
            return;
        }

        if (!executable_exists("sfdisk") || !executable_exists("mkfs.ext4"))
            throw std::runtime_error("Image creation requires sfdisk and mkfs.ext4.");
        TemporaryDirectory temporary("alfs-image");
        const auto staged_rootfs = temporary.path() / "rootfs";
        copy_staged_rootfs(opts.rootfs_dir, staged_rootfs, excluded_sources);
        rewrite_fstab(staged_rootfs, root_uuid, esp_uuid, has_esp);
        if (initramfs_path.empty() && opts.generate_initramfs)
        {
            const auto generated = staged_rootfs / "boot" / ("initramfs-" + kernel_version + ".img");
            const auto dracut = find_rootfs_executable(staged_rootfs, "dracut");
            const auto mkinitfs = find_rootfs_executable(staged_rootfs, "mkinitfs");
            if (!dracut.empty() || !mkinitfs.empty())
            {
                NamespaceJail jail(staged_rootfs, opts.log_dir / "ownership-map.tsv");
                const std::string command = !dracut.empty()
                    ? "dracut --force " + shell_quote("/boot/" + generated.filename().string()) + " " + shell_quote(kernel_version)
                    : "mkinitfs -o " + shell_quote("/boot/" + generated.filename().string()) + " " + shell_quote(kernel_version);
                if (jail.run_in_context(core::ExecContext::ChrootRoot, command, {}, "/") != 0)
                    throw std::runtime_error("In-root initramfs generator failed.");
            }
            else
                create_newc_initramfs(staged_rootfs, kernel_version, generated, root_uuid);
            initramfs_path = generated;
        }
        else if (!initramfs_path.empty())
            initramfs_path = staged_rootfs / "boot" / initramfs_path.filename();

        const auto raw_image = format == ImageFormat::Raw ? opts.output_file : temporary.path() / "image.raw";
        if (!raw_image.parent_path().empty())
            std::filesystem::create_directories(raw_image.parent_path());
        std::ofstream sparse(raw_image, std::ios::binary | std::ios::trunc);
        if (!sparse)
            throw std::runtime_error("Unable to create raw disk image: " + raw_image.string());
        sparse.seekp(static_cast<std::streamoff>(disk_bytes - 1));
        sparse.put('\0');
        sparse.close();
        std::string partition_script = "label: gpt\nunit: sectors\nlabel-id: " + disk_uuid + "\n\n";
        if (has_bios)
            partition_script += "start=" + std::to_string(bios_start) + ", size=" + std::to_string(bios_size) + ", type=21686148-6449-6E6F-744E-656564454649, uuid=" + bios_uuid + "\n";
        if (has_esp)
            partition_script += "start=" + std::to_string(esp_start) + ", size=" + std::to_string(esp_size) + ", type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, uuid=" + esp_uuid + "\n";
        const std::string root_type = x86_64 ? "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709" : "B921B045-1DF0-41C3-AF44-04C6F280D3FA";
        partition_script += "start=" + std::to_string(root_start) + ", size=" + std::to_string(root_size) + ", type=" + root_type + ", uuid=" + root_uuid + "\n";
        if (run_process({"sfdisk", raw_image.string()}, partition_script) != 0)
            throw std::runtime_error("sfdisk failed to write the GPT image layout.");

        const auto root_partition = temporary.path() / "root.ext4";
        std::ofstream root_sparse(root_partition, std::ios::binary | std::ios::trunc);
        root_sparse.seekp(static_cast<std::streamoff>(root_size * kSectorBytes - 1));
        root_sparse.put('\0');
        root_sparse.close();
        if (run_process({"mkfs.ext4", "-F", "-L", "alfs-root", "-U", fs_uuid,
                         "-d", staged_rootfs.string(), root_partition.string()}) != 0)
            throw std::runtime_error("mkfs.ext4 failed to create the root partition image.");
        const auto ownership_map = opts.log_dir / "ownership-map.tsv";
        std::ifstream ownership(ownership_map);
        std::string row;
        while (std::getline(ownership, row))
        {
            std::istringstream fields(row);
            std::string path, uid, gid;
            if (!std::getline(fields, path, '\t') || !std::getline(fields, uid, '\t') || !std::getline(fields, gid))
                continue;
            unsigned long long parsed_uid = 0, parsed_gid = 0;
            const auto uid_result = std::from_chars(uid.data(), uid.data() + uid.size(), parsed_uid);
            const auto gid_result = std::from_chars(gid.data(), gid.data() + gid.size(), parsed_gid);
            const auto normalized_path = std::filesystem::path(path).lexically_normal();
            const auto relative_path = normalized_path.relative_path();
            const auto component = relative_path.begin();
            const std::string first_component = component == relative_path.end() ? std::string{} : component->string();
            if (uid_result.ec != std::errc{} || gid_result.ec != std::errc{} || path.empty() ||
                !normalized_path.is_absolute() || path.find("..") != std::string::npos ||
                first_component == "sources" || first_component == "tmp")
                continue;
            if (parsed_uid > std::numeric_limits<std::uint32_t>::max() ||
                parsed_gid > std::numeric_limits<std::uint32_t>::max())
                continue;
            const std::string target = "\"/" + relative_path.generic_string() + "\"";
            const std::string uid_cmd = "set_inode_field " + target + " uid " + std::to_string(parsed_uid);
            const std::string gid_cmd = "set_inode_field " + target + " gid " + std::to_string(parsed_gid);
            if (run_process({"debugfs", "-w", "-R", uid_cmd, root_partition.string()}) != 0 ||
                run_process({"debugfs", "-w", "-R", gid_cmd, root_partition.string()}) != 0)
                throw std::runtime_error("debugfs failed to apply a recorded UID/GID override.");
        }
        write_at_offset(root_partition, raw_image, root_start * kSectorBytes);

        if (has_esp)
        {
            if (!executable_exists("mkfs.vfat") || !executable_exists("mcopy") || !executable_exists("mmd"))
                throw std::runtime_error("UEFI image creation requires mkfs.vfat and mtools (mcopy, mmd).");
            const auto esp_image = temporary.path() / "esp.fat";
            std::ofstream esp_sparse(esp_image, std::ios::binary | std::ios::trunc);
            esp_sparse.seekp(static_cast<std::streamoff>(esp_size * kSectorBytes - 1));
            esp_sparse.put('\0');
            esp_sparse.close();
            if (run_process({"mkfs.vfat", "-F", "32", "-n", "ALFS-EFI", esp_image.string()}) != 0)
                throw std::runtime_error("mkfs.vfat failed to create the ESP.");
            if (run_process({"mmd", "-i", esp_image.string(), "::/EFI"}) != 0 ||
                run_process({"mmd", "-i", esp_image.string(), "::/EFI/BOOT"}) != 0)
                throw std::runtime_error("Unable to create the EFI boot directory in the ESP.");
            const std::string kernel_dest = "::/" + kernel_path.filename().string();
            if (run_process({"mcopy", "-i", esp_image.string(), kernel_path.string(), kernel_dest}) != 0)
                throw std::runtime_error("Unable to copy the kernel into the ESP.");
            if (!initramfs_path.empty())
            {
                const std::string initrd_dest = "::/" + initramfs_path.filename().string();
                if (run_process({"mcopy", "-i", esp_image.string(), initramfs_path.string(), initrd_dest}) != 0)
                    throw std::runtime_error("Unable to copy the initramfs into the ESP.");
            }
            const auto grub_cfg = temporary.path() / "grub.cfg";
            std::ofstream grub(grub_cfg);
            grub << "search --no-floppy --fs-uuid --set=root " << fs_uuid
                 << " || set root=(hd0,gpt" << root_partition_number << ")\n"
                    "set timeout=5\nmenuentry 'ALFS Linux' {\n"
                 << "  linux /boot/" << kernel_path.filename().string() << " root=PARTUUID=" << root_uuid << " " << opts.kernel_cmdline << "\n";
            if (!initramfs_path.empty())
                grub << "  initrd /boot/" << initramfs_path.filename().string() << "\n";
            grub << "}\n";
            grub.close();
            if (run_process({"mcopy", "-i", esp_image.string(), grub_cfg.string(), "::/EFI/BOOT/grub.cfg"}) != 0)
                throw std::runtime_error("Unable to copy the UEFI grub.cfg.");
            const std::string efi_name = opts.target_arch == "aarch64" ? "BOOTAA64.EFI" : "BOOTX64.EFI";
            const auto efi_path = staged_rootfs / "boot/efi/EFI/BOOT" / efi_name;
            if (std::filesystem::is_regular_file(efi_path))
            {
                if (run_process({"mcopy", "-i", esp_image.string(), efi_path.string(), "::/EFI/BOOT/" + efi_name}) != 0)
                    throw std::runtime_error("Unable to copy the existing EFI loader into the ESP.");
            }
            else if (executable_exists("grub-mkstandalone"))
            {
                const auto generated_efi = temporary.path() / efi_name;
                const std::string target = opts.target_arch == "aarch64" ? "arm64-efi" : "x86_64-efi";
                if (run_process({"grub-mkstandalone", "-O", target, "-o", generated_efi.string(),
                                 "--locales=", "--fonts=", "--themes=", "boot/grub/grub.cfg=" + grub_cfg.string()}) != 0)
                    throw std::runtime_error("grub-mkstandalone failed to create an EFI loader.");
                if (run_process({"mcopy", "-i", esp_image.string(), generated_efi.string(), "::/EFI/BOOT/" + efi_name}) != 0)
                    throw std::runtime_error("Unable to copy the EFI loader into the ESP.");
            }
            else
                throw std::runtime_error("UEFI boot requires an existing EFI loader or grub-mkstandalone.");
            write_at_offset(esp_image, raw_image, esp_start * kSectorBytes);
        }

        const auto staged_grub = staged_rootfs / "boot/grub/grub.cfg";
        std::filesystem::create_directories(staged_grub.parent_path());
        {
            std::ofstream grub(staged_grub);
            grub << "search --no-floppy --fs-uuid --set=root " << fs_uuid
                 << " || set root=(hd0,gpt" << root_partition_number << ")\n"
                    "set timeout=5\nmenuentry 'ALFS Linux' {\n"
                 << "  linux /boot/" << kernel_path.filename().string() << " root=PARTUUID=" << root_uuid << " " << opts.kernel_cmdline << "\n";
            if (!initramfs_path.empty())
                grub << "  initrd /boot/" << initramfs_path.filename().string() << "\n";
            grub << "}\n";
        }
        if (has_bios)
        {
            if (executable_exists("grub-bios-setup"))
            {
                std::filesystem::path grub_modules;
                for (const auto &candidate : {
                         staged_rootfs / "usr/lib/grub/i386-pc",
                         std::filesystem::path("/usr/lib/grub/i386-pc"),
                         std::filesystem::path("/usr/lib64/grub/i386-pc")})
                {
                    if (std::filesystem::is_directory(candidate))
                    {
                        grub_modules = candidate;
                        break;
                    }
                }
                if (grub_modules.empty() || !std::filesystem::is_regular_file(grub_modules / "boot.img"))
                    throw std::runtime_error("Unable to locate the GRUB i386-pc modules and boot.img.");
                if (!executable_exists("grub-mkimage"))
                    throw std::runtime_error("BIOS boot image creation requires grub-mkimage.");
                const auto grub_directory = temporary.path() / "grub-bios";
                std::filesystem::create_directories(grub_directory);
                std::filesystem::copy_file(grub_modules / "boot.img", grub_directory / "boot.img",
                    std::filesystem::copy_options::overwrite_existing);
                const auto device_map = grub_directory / "device.map";
                {
                    std::ofstream map(device_map);
                    if (!map)
                        throw std::runtime_error("Unable to write the temporary GRUB device map.");
                    map << "(hd0) " << std::filesystem::absolute(raw_image).lexically_normal().string() << '\n';
                }
                const std::string prefix = "(hd0,gpt" + std::to_string(root_partition_number) + ")/boot/grub";
                const auto core_image = grub_directory / "core.img";
                if (run_process({"grub-mkimage", "-d", grub_modules.string(), "-O", "i386-pc",
                                 "-p", prefix, "-o", core_image.string(), "biosdisk", "part_gpt",
                                 "ext2", "search", "search_fs_uuid", "normal", "linux", "configfile"}) != 0)
                    throw std::runtime_error("grub-mkimage failed to create the BIOS core image.");
                if (run_process({"grub-bios-setup", "--directory=" + grub_directory.string(),
                                 "--device-map=" + device_map.string(), raw_image.string()}) != 0)
                    throw std::runtime_error("grub-bios-setup failed to install the BIOS bootloader.");
            }
            else
            {
                if (!executable_exists("grub-install"))
                    throw std::runtime_error("BIOS boot image creation requires grub-bios-setup or grub-install.");
                if (run_process({"grub-install", "--target=i386-pc", "--boot-directory=" + (staged_rootfs / "boot").string(),
                                 "--modules=biosdisk part_gpt ext2 search search_fs_uuid normal linux configfile", raw_image.string()}) != 0)
                    throw std::runtime_error("grub-install failed to install the BIOS bootloader.");
            }
        }
        if (format == ImageFormat::Qcow2)
        {
            if (!opts.output_file.parent_path().empty())
                std::filesystem::create_directories(opts.output_file.parent_path());
            if (!executable_exists("qemu-img"))
                throw std::runtime_error("qcow2 output requires qemu-img.");
            if (run_process({"qemu-img", "convert", "-f", "raw", "-O", "qcow2", raw_image.string(), opts.output_file.string()}) != 0)
                throw std::runtime_error("qemu-img failed to convert the raw image to qcow2.");
        }
    }
} // namespace alfs::runner
