#include "alfs/core/ExecContext.hpp"
#include "alfs/core/Paths.hpp"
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
} // namespace

namespace detail
{
void apply_image_ownership(const std::filesystem::path &staged_rootfs,
                           const std::map<std::string, ArchiveOwnership> &owners,
                           const std::filesystem::path &partition,
                           const std::filesystem::path &work_dir)
{
    const std::filesystem::path script_path = work_dir / "ownership.debugfs";
    {
        std::ofstream script(script_path, std::ios::trunc);
        const auto write = [&](const std::string &path, std::uint64_t uid, std::uint64_t gid)
        {
            const std::string quoted = debugfs_quote(path);
            script << "set_inode_field " << quoted << " uid " << uid << '\n'
                   << "set_inode_field " << quoted << " gid " << gid << '\n';
        };
        // Hard links share one inode: it gets the owner recorded for any of
        // its names (else root), set once, so an unrecorded second name does
        // not hand a recorded file back to root.
        struct LinkedInode
        {
            std::string path;
            std::optional<ArchiveOwnership> owner;
        };
        std::map<std::pair<dev_t, ino_t>, LinkedInode> linked;
        const auto add = [&](const std::filesystem::path &host_path, const std::string &path)
        {
            const auto found = owners.find(path);
            struct stat info{};
            if (::lstat(host_path.c_str(), &info) == 0 && !S_ISDIR(info.st_mode) &&
                info.st_nlink > 1)
            {
                LinkedInode &inode = linked[{info.st_dev, info.st_ino}];
                if (inode.path.empty())
                    inode.path = path;
                if (!inode.owner && found != owners.end())
                    inode.owner = found->second;
                return;
            }
            write(path, found == owners.end() ? 0 : found->second.uid,
                  found == owners.end() ? 0 : found->second.gid);
        };
        add(staged_rootfs, "/");
        for (std::filesystem::recursive_directory_iterator it(staged_rootfs), end; it != end; ++it)
            add(it->path(), "/" + it->path().lexically_relative(staged_rootfs).generic_string());
        for (const auto &[inode, entry] : linked)
            write(entry.path, entry.owner ? entry.owner->uid : 0,
                  entry.owner ? entry.owner->gid : 0);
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
} // namespace detail

namespace
{
/// @brief Checks whether one relative path equals or descends from a directory prefix.
/// @param path Candidate path relative to the filesystem root.
/// @param prefix Directory to match.
/// @return True when prefix consumes the full path or an initial path segment.
/// @throws None.
bool is_path_within(const std::filesystem::path &path, const std::filesystem::path &prefix)
{
    return core::is_same_or_below(path, prefix);
}
} // namespace

namespace detail
{
std::filesystem::path sources_path_relative_to_root(const std::filesystem::path &rootfs,
                                                    const std::filesystem::path &sources_dir)
{
    const auto absolute_rootfs = std::filesystem::absolute(rootfs).lexically_normal();
    const auto absolute_sources = std::filesystem::absolute(sources_dir).lexically_normal();
    auto relative = absolute_sources.lexically_relative(absolute_rootfs);
    const auto first = relative.begin();
    if (relative.empty() || relative == "." || first == relative.end() || *first == "..")
        return {};
    return relative;
}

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
    options.require_mount = false;
    (void)deploy_rootfs(options);
}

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
        std::string device;
        std::string mountpoint;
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
} // namespace detail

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
} // namespace alfs::runner
