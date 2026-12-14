#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace alfs::runner
{

/// @brief A version found in the target's documentation directories.
struct DocumentedVersion
{
    /// @brief Version taken from the directory name.
    std::string version;
    /// @brief Directory it was taken from, such as `<rootfs>/usr/share/doc/foo-1.2`.
    std::filesystem::path directory;
};

/// @brief One package that `add --register` records without building it.
struct RegistrationEntry
{
    /// @brief Fully qualified plan node identifier.
    std::string node_id;
    /// @brief Human-readable package name.
    std::string name;
    /// @brief Version that will be recorded.
    std::string version;
    /// @brief Documentation directory the version was found in; empty when it
    ///        is the book's version and was not confirmed on the target.
    std::filesystem::path evidence;
    /// @brief Whether the record is marked as explicitly requested.
    bool explicit_install = false;
};

/// @brief Looks for the package's versioned documentation directory on the target.
///
/// @details Book packages install their documentation as
/// `/usr/share/doc/<name>-<version>` (`--docdir`). The name is taken from
/// the primary source archive (`foo-1.2.3.tar.xz` gives `foo`), and when
/// several versions are present the newest wins.
///
/// @param rootfs Target root filesystem.
/// @param node Package node whose primary archive names the package.
/// @return The newest documented version, or no value when none is found.
/// @throws None.
[[nodiscard]] std::optional<DocumentedVersion>
find_documented_version(const std::filesystem::path &rootfs, const core::PackageNode &node);

/// @brief Lists the plan nodes to record and the version each one gets.
///
/// @details A version documented on the target wins over the book's version
/// (`infer_node_version`).
///
/// @param rootfs Target root filesystem.
/// @param plan Resolved plan holding the nodes.
/// @param node_ids Nodes to record, in the order they are listed.
/// @param explicit_ids Package IDs the user named (a group member names its group).
/// @return One entry per node.
/// @throws std::out_of_range If a node ID is not part of the plan.
[[nodiscard]] std::vector<RegistrationEntry>
plan_package_registration(const std::filesystem::path &rootfs, const core::BuildPlan &plan,
                          const std::vector<std::string> &node_ids,
                          const std::vector<std::string> &explicit_ids);

/// @brief Records already present packages in the target's installed database.
///
/// @details Each record gets the node's dependencies, the entry's version,
/// and the current time; a package already recorded keeps its install time
/// and explicit mark. The plan's target metadata is stored with the database.
///
/// @param rootfs Target root filesystem.
/// @param plan Resolved plan holding the nodes.
/// @param entries Packages to record, as `plan_package_registration` lists them.
/// @throws std::runtime_error If the database cannot be read or written.
/// @throws std::out_of_range If an entry names a node that is not in the plan.
void register_packages(const std::filesystem::path &rootfs, const core::BuildPlan &plan,
                       const std::vector<RegistrationEntry> &entries);

} // namespace alfs::runner
