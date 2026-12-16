#include "alfs/runner/ImageBuilder.hpp"

#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/EventStream.hpp"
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
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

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
                                     std::strerror(errno));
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
        }
    }

    /// @brief Returns the temporary directory path.
    /// @return Directory owned by this guard.
    /// @throws None.
    const std::filesystem::path &path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// @brief Runs a host executable with explicit arguments and optional standard input.
/// @param arguments Executable name followed by argv values.
/// @param input Bytes to provide through standard input.
/// @param stdout_file File that receives standard output; empty inherits it.
/// @param stderr_file File that receives standard error; empty inherits it.
/// @return Exit status of the child process (128 when it died by a signal).
/// @throws std::runtime_error If process setup or waiting fails.
int run_process(const std::vector<std::string> &arguments, std::string_view input = {},
                const std::filesystem::path &stdout_file = {},
                const std::filesystem::path &stderr_file = {})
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
                                     std::strerror(errno));
        return descriptor;
    };
    const int out_descriptor = open_output(stdout_file);
    int err_descriptor = -1;
    int pipe_fds[2] = {-1, -1};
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
    if (!input.empty() && ::pipe2(pipe_fds, O_CLOEXEC) != 0)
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

/// @brief Quotes a path for a debugfs command script.
/// @details debugfs reads `"..."` as one argument and `""` inside it as a
/// literal quote; a backslash has no special meaning.
/// @param path In-filesystem path.
/// @return Quoted path.
/// @throws std::runtime_error If the path contains a newline (scripts are line based).
std::string debugfs_quote(std::string_view path)
{
    if (path.find_first_of("\n\r") != std::string_view::npos)
        throw std::runtime_error("Unable to set the owner of a path with a line break: " +
                                 std::string(path));
    std::string quoted = "\"";
    for (const char character : path)
    {
        if (character == '"')
            quoted += "\"\"";
        else
            quoted.push_back(character);
    }
    quoted.push_back('"');
    return quoted;
}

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
                           const std::filesystem::path &work_dir)
{
    const std::filesystem::path script_path = work_dir / "ownership.debugfs";
    {
        std::ofstream script(script_path, std::ios::trunc);
        const auto add = [&](const std::string &path)
        {
            const auto found = owners.find(path);
            const std::uint64_t uid = found == owners.end() ? 0 : found->second.uid;
            const std::uint64_t gid = found == owners.end() ? 0 : found->second.gid;
            const std::string quoted = debugfs_quote(path);
            script << "set_inode_field " << quoted << " uid " << uid << '\n'
                   << "set_inode_field " << quoted << " gid " << gid << '\n';
        };
        add("/");
        for (std::filesystem::recursive_directory_iterator it(staged_rootfs), end; it != end; ++it)
            add("/" + it->path().lexically_relative(staged_rootfs).generic_string());
        script.close();
        if (!script)
            throw std::runtime_error("Unable to write " + script_path.string());
    }
    const std::filesystem::path log_path = work_dir / "ownership.debugfs.log";
    if (run_process({"debugfs", "-w", "-f", script_path.string(), partition.string()}, {},
                    "/dev/null", log_path) != 0)
        throw std::runtime_error("debugfs failed to set the owners of the root filesystem.");
    std::ifstream log(log_path);
    for (std::string line; std::getline(log, line);)
    {
        // The first line is the version banner ("debugfs 1.47.2 (1-Jan-2025)").
        if (line.empty() || line.starts_with("debugfs "))
            continue;
        throw std::runtime_error("debugfs could not set an owner in the root filesystem: " + line);
    }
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
        const std::filesystem::path candidate = std::filesystem::path(directory) / name;
        struct stat info{};
        if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            ::access(candidate.c_str(), X_OK) == 0)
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
bool is_path_within(const std::filesystem::path &path, const std::filesystem::path &prefix)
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
std::filesystem::path sources_path_relative_to_root(const std::filesystem::path &rootfs,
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
                        const std::filesystem::path &sources_dir)
{
    if (!std::filesystem::is_directory(rootfs))
        throw std::runtime_error("Root filesystem directory does not exist: " + rootfs.string());
    std::filesystem::create_directories(destination);
    DeployOptions options;
    options.rootfs = rootfs;
    options.target = destination;
    options.sources_dir = sources_dir;
    options.apply_owners = false;
    options.force = true;
    (void)deploy_rootfs(options);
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
            is_path_within(relative, "var/lib/alfs/overlay") || relative == "var/lib/alfs/lock")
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
void write_at_offset(const std::filesystem::path &source, const std::filesystem::path &destination,
                     std::uint64_t offset)
{
    std::ifstream input(source, std::ios::binary);
    std::fstream output(destination, std::ios::binary | std::ios::in | std::ios::out);
    if (!input || !output)
        throw std::runtime_error("Unable to open image partition files for copying.");
    // The disk image is a fresh sparse file, so runs of zeros are skipped
    // instead of written: the copy stays sparse and fast.
    std::array<char, 1024 * 1024> buffer{};
    std::uint64_t position = offset;
    while (input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count <= 0)
            break;
        if (std::any_of(buffer.begin(), buffer.begin() + count, [](char byte) { return byte != 0; }))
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
        throw std::runtime_error("Unable to size " + path.string() + " to " +
                                 std::to_string(size) + " bytes.");
}

/// @brief Holds an output file under a temporary name until it is complete.
///
/// @details The image is written next to its destination and renamed over it
/// only at the end, so a failed or interrupted build never leaves a
/// half-written image under the requested name (nor destroys an older one).
class PendingOutput
{
public:
    /// @brief Picks the temporary name next to @p destination.
    /// @param destination Final output path; its directory is created.
    /// @throws std::filesystem::filesystem_error If the directory cannot be created.
    explicit PendingOutput(std::filesystem::path destination)
        : destination_(std::move(destination)),
          path_(sibling_temporary_path(destination_, ".alfs-image-"))
    {
        if (!destination_.parent_path().empty())
            std::filesystem::create_directories(destination_.parent_path());
    }
    PendingOutput(const PendingOutput &) = delete;
    PendingOutput &operator=(const PendingOutput &) = delete;
    PendingOutput(PendingOutput &&) = delete;
    PendingOutput &operator=(PendingOutput &&) = delete;

    /// @brief Removes the temporary file unless it was committed.
    /// @throws None.
    ~PendingOutput()
    {
        if (!committed_)
            (void)::unlink(path_.c_str());
    }

    /// @brief Returns the temporary path to write.
    /// @return Temporary path.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const { return path_; }

    /// @brief Renames the finished file over the destination.
    /// @throws std::runtime_error If the rename fails.
    void commit()
    {
        if (::rename(path_.c_str(), destination_.c_str()) != 0)
            throw std::runtime_error("Unable to move the finished image to " +
                                     destination_.string() + ": " + std::strerror(errno));
        committed_ = true;
    }

private:
    std::filesystem::path destination_;
    std::filesystem::path path_;
    bool committed_ = false;
};

/// @brief Rewrites fstab with stable partition identifiers for image boot.
/// @param rootfs Staged root filesystem.
/// @param root_partuuid Root partition UUID.
/// @param esp_partuuid EFI System Partition UUID when present.
/// @param has_esp Whether the layout includes an EFI System Partition.
/// @throws std::runtime_error If the fstab cannot be written.
void rewrite_fstab(const std::filesystem::path &rootfs, std::string_view root_partuuid,
                   std::string_view esp_partuuid, bool has_esp)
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
void write_newc(const std::filesystem::path &tree, const std::filesystem::path &output_file)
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
            if ((status.permissions() & std::filesystem::perms::owner_exec) !=
                std::filesystem::perms::none)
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
    std::reverse(pending.begin(), pending.end());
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
        for (auto it = expanded.rbegin(); it != expanded.rend(); ++it)
            pending.push_back(*it);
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
    if (data.size() < 64 || data.compare(0, 4, "\x7f" "ELF") != 0 || data[5] != 1)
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
        for (std::uint64_t entry = segment.offset; entry + 2 * word <= segment.offset + segment.filesz;
             entry += 2 * word)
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
    std::filesystem::permissions(destination, std::filesystem::perms::owner_all |
                                                  std::filesystem::perms::group_read |
                                                  std::filesystem::perms::group_exec |
                                                  std::filesystem::perms::others_read |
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
            const auto destination = tree / "lib" / std::filesystem::path(needs.interpreter).filename();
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

/// @brief Locates an executable helper inside a target root filesystem.
/// @param rootfs Target root filesystem to search.
/// @param name Executable basename.
/// @return Its host path, or an empty path when it is unavailable.
/// @throws None.
std::filesystem::path find_rootfs_executable(const std::filesystem::path &rootfs,
                                             std::string_view name)
{
    const auto found = find_rootfs_command(rootfs, name);
    return found ? rootfs / *found : std::filesystem::path{};
}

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
    copy_staged_rootfs(rootfs, destination, sources_dir);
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
    // The kernel mounts nothing for init: these are its mount points.
    for (const char *directory : {"dev", "proc", "sys", "run", "newroot"})
        std::filesystem::create_directories(tree / directory);
    std::filesystem::create_symlink("bin", tree / "sbin");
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
    copy_runtime_libraries(rootfs, tree);
    const auto modules = rootfs / "lib/modules" / kernel_version;
    const auto staged_modules = tree / "lib/modules" / kernel_version;
    if (std::filesystem::is_directory(modules))
    {
        std::filesystem::create_directories(staged_modules);
        for (const auto &entry : std::filesystem::recursive_directory_iterator(modules))
        {
            const auto relative = entry.path().lexically_relative(modules);
            const bool wanted =
                relative == "modules.dep" || relative == "modules.order" ||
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
    const auto raw_archive = temporary.path() / "initramfs.cpio";
    write_newc(tree, raw_archive);
    if (!output_file.parent_path().empty())
        std::filesystem::create_directories(output_file.parent_path());
    // zstd-compressed initramfs images need Linux 5.9 or newer on the target.
    compress_file_zstd(raw_archive, output_file);
}

/// @brief Stages a root filesystem and builds the requested disk layout.
/// @param plan Loaded plan supplying the target architecture and rootfs metadata.
/// @param opts Image paths, layout, boot, and dry-run options.
/// @return None.
/// @throws std::runtime_error If validation, staging, or a host tool fails.
void ImageBuilder::build(const core::BuildPlan &plan, const ImageBuildOptions &opts) const
{
    const ImageFormat format =
        opts.format_explicit
            ? opts.format
            : (opts.output_file.extension() == ".qcow2" ? ImageFormat::Qcow2 : opts.format);
    const bool x86_64 = opts.target_arch == "x86_64" || opts.target_arch == "x86-64";
    const bool has_bios =
        x86_64 && (opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Bios);
    const bool has_esp = opts.boot_mode == BootMode::Hybrid || opts.boot_mode == BootMode::Uefi;
    if (opts.root_fstype != "ext4")
        throw std::runtime_error("ImageBuilder currently supports ext4 root filesystems only.");
    if (opts.target_arch != "x86_64" && opts.target_arch != "x86-64" &&
        opts.target_arch != "aarch64")
        throw std::runtime_error("ImageBuilder supports x86_64 and aarch64 targets only.");
    if (opts.boot_mode == BootMode::Bios && !x86_64)
        throw std::runtime_error("Legacy BIOS boot is available only for x86_64 images.");
    // FAT32 needs at least 65525 clusters; with one-sector clusters that is ~33 MiB.
    if (has_esp && opts.esp_size_mb < 33)
        throw std::runtime_error("ESP size must be at least 33 MiB (FAT32 minimum).");
    if (opts.kernel_cmdline.find_first_of("\r\n") != std::string::npos ||
        opts.kernel_cmdline.find('\0') != std::string::npos)
        throw std::runtime_error("Kernel command line must not contain newline or NUL characters.");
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
    TemporaryDirectory temporary("alfs-image");
    const auto staged_rootfs = temporary.path() / "rootfs";
    copy_staged_rootfs(opts.rootfs_dir, staged_rootfs, opts.sources_dir);
    rewrite_fstab(staged_rootfs, root_uuid, esp_uuid, has_esp);
    steps.next("initramfs", "Initramfs");
    if (initramfs_path.empty() && opts.generate_initramfs)
    {
        const auto generated = staged_rootfs / "boot" / ("initramfs-" + kernel_version + ".img");
        const auto dracut = find_rootfs_executable(staged_rootfs, "dracut");
        const auto mkinitfs = find_rootfs_executable(staged_rootfs, "mkinitfs");
        if (!dracut.empty() || !mkinitfs.empty())
        {
            NamespaceJail jail(staged_rootfs, opts.log_dir / "ownership-map.tsv");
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
    const std::string root_type =
        x86_64 ? "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709" : "B921B045-1DF0-41C3-AF44-04C6F280D3FA";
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
    apply_image_ownership(
        staged_rootfs,
        detail::load_rootfs_ownership(opts.log_dir / "ownership-map.tsv", opts.rootfs_dir),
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
        if (run_process({"qemu-img", "convert", "-f", "raw", "-O", "qcow2", raw_image.string(),
                         output.path().string()}) != 0)
            throw std::runtime_error("qemu-img failed to convert the raw image to qcow2.");
    }
    output.commit();
}
} // namespace alfs::runner
