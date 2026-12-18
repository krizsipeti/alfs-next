#pragma once

/// @file
/// @brief Internal declarations shared by the ImageBuilder*.cpp files; not installed.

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

/// @brief Helpers shared between the ImageBuilder implementation files.
namespace alfs::runner::detail
{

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
