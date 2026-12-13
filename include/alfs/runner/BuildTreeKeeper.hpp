#pragma once

#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief A rewritten symbolic link that pointed into a kept build tree.
struct RelinkedSymlink
{
    /// @brief Link path inside the target, such as `/usr/lib/modules/6.1/build`.
    std::string path;
    /// @brief New link target under /usr/src.
    std::string target;
};

/// @brief Where a build tree was kept and which links now point to it.
struct KeptBuildTree
{
    /// @brief Kept tree on the host, under `<rootfs>/usr/src`.
    std::filesystem::path host_path;
    /// @brief Kept tree as the target system sees it, such as `/usr/src/linux-6.1`.
    std::string target_path;
    /// @brief Kernel module links (`build`, `source`) repointed to the kept tree.
    std::vector<RelinkedSymlink> relinked;
};

/// @brief Tells whether a `keep_build_trees` entry names a package.
///
/// @param entry Node ID (`lfs:ch-bootable-kernel`), the ID without its book
///        prefix (`ch-bootable-kernel`), or the package name with or without
///        its version (`Linux-7.3.6`, `linux`).
/// @param node Package node.
/// @return True when the entry names the node, ignoring case.
/// @throws None.
[[nodiscard]] bool keep_entry_matches(std::string_view entry, const core::PackageNode &node);

/// @brief Moves a successfully built source tree to `/usr/src` in the target.
///
/// @details A tree of the same name already under `/usr/src` is replaced.
/// Kernel module `build` and `source` links under `/usr/lib/modules` (and a
/// separate `/lib/modules`) that point into the old tree, by its sandbox path
/// `/sources/<name>` or its host path, are repointed to the kept tree, so
/// out-of-tree modules build against it.
///
/// @param rootfs_dir Target root filesystem on the host.
/// @param sources_dir Sources directory on the host.
/// @param tree Extracted source tree under @p sources_dir.
/// @return Where the tree went and which links were rewritten.
/// @throws std::runtime_error If the tree cannot be moved or a link rewritten.
KeptBuildTree keep_build_tree(const std::filesystem::path &rootfs_dir,
                              const std::filesystem::path &sources_dir,
                              const std::filesystem::path &tree);
} // namespace alfs::runner
