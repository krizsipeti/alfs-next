#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/InstalledDatabase.hpp"

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{

/// @brief One installed package whose book version is newer than the recorded one.
struct PackageUpgrade
{
    /// @brief Fully qualified node identifier shared by the database and the book.
    std::string node_id;
    /// @brief Human-readable package name from the book.
    std::string name;
    /// @brief Version recorded in the installed-package database.
    std::string installed_version;
    /// @brief Version the current book checkout (or plan) describes.
    std::string book_version;
};

/// @brief Compares two package version strings component by component.
///
/// @details Digit runs compare numerically and letter runs alphabetically;
/// `.`, `-`, `_`, and `+` only separate components. A version that ends where
/// the other continues with a pre-release word (`alpha`, `beta`, `pre`, `rc`)
/// is the newer one, trailing zero components change nothing (`1.2` equals
/// `1.2.0`), and any other extra component makes a version newer
/// (`1.2.3` < `1.2.3a` < `1.2.4`, `1.0rc1` < `1.0`).
///
/// @param left First version.
/// @param right Second version.
/// @return Negative when @p left is older, zero when equal, positive when newer.
/// @throws None.
[[nodiscard]] int compare_package_versions(std::string_view left, std::string_view right);

/// @brief Lists the installed packages whose book version is newer.
///
/// @details A package is compared when the book (or plan) has a node with the
/// same node ID and both versions are known (`infer_node_version` supplies the
/// book side). Packages the book no longer has are left out.
///
/// @param database Target's installed-package database.
/// @param book_nodes Package nodes loaded from the current books or a plan.
/// @param limit_to Node IDs to consider; empty considers every installed package.
/// @return Upgradable packages ordered by node ID.
/// @throws None.
[[nodiscard]] std::vector<PackageUpgrade>
find_package_upgrades(const InstalledDatabase &database,
                      const std::vector<core::PackageNode> &book_nodes,
                      const std::set<std::string> &limit_to = {});

} // namespace alfs::runner
