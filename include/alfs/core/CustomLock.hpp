#pragma once

#include "alfs/core/CargoVendor.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief The resolved upstream release of a tracked custom package, as the lock records it.
struct CustomRelease
{
    /// @brief Version of the release, such as `5.1.2`.
    std::string version;
    /// @brief Git tag of the release; empty for a file found on a web page.
    std::string tag;
    /// @brief Commit of the tag or branch; empty when the source does not tell.
    std::string commit;
    /// @brief Download URL of the source file.
    std::string url;
    /// @brief Name of the source file in the sources directory.
    std::string filename;
    /// @brief SHA-256 of the source file, computed when `custom-update` downloaded it.
    std::string sha256;
    /// @brief Size of the source file in bytes.
    std::uintmax_t size = 0;
    /// @brief Checksum the upstream published and the download matched, as
    ///        `<algorithm>:<hex>` (`sha256:...` from GitHub, `md5:...` from SourceForge);
    ///        empty when the upstream publishes none.
    std::string upstream_checksum;
    /// @brief The recipe's source settings this release was resolved for (custom_source_key()).
    std::string source_key;
    /// @brief UTC time of the resolution (ISO 8601).
    std::string resolved_at;
    /// @brief The dependencies the release's build files declare, as `<kind>:<name>`
    ///        (`pkg-config:glib-2.0`, see core::declared_dependency_key()), sorted; empty when
    ///        the release was not read or declares none. `custom-update` compares them with
    ///        the next release's.
    std::vector<std::string> dependencies;
    /// @brief The crates.io crates of a `build = "cargo"` release, from its `Cargo.lock`
    ///        (core::parse_cargo_lock()); downloaded and vendored before its offline build.
    std::vector<VendoredCrate> crates;

    /// @brief Compares every field.
    /// @param other Release to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const CustomRelease &other) const = default;
};

/// @brief Releases of a lock file, keyed by package ID.
using CustomLock = std::map<std::string, CustomRelease>;

/// @brief Reads a custom packages lock file.
///
/// @details A missing file is an empty lock. Every entry needs a valid version, an
/// http(s) or ftp URL, a safe file name, a SHA-256, and its source key.
///
/// @param path Lock file (custom_lock_path()).
/// @return The releases by package ID.
/// @throws std::runtime_error If the file cannot be read, is not valid TOML, has another
///         schema, or holds an incomplete entry.
[[nodiscard]] CustomLock read_custom_lock(const std::filesystem::path &path);

/// @brief Formats a custom packages lock file.
/// @param lock Releases to record.
/// @param custom_file Name of the custom packages file, for the header comment.
/// @return TOML text: a header, `schema = 1`, and one `[release."<id>"]` table per package
///         in ID order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string format_custom_lock(const CustomLock &lock, std::string_view custom_file);

/// @brief Writes a custom packages lock file in one durable step.
/// @param path Lock file.
/// @param lock Releases to record.
/// @param custom_file Name of the custom packages file, for the header comment.
/// @throws std::runtime_error If the file cannot be written; the old file is then unchanged.
void write_custom_lock(const std::filesystem::path &path, const CustomLock &lock,
                       std::string_view custom_file);

/// @brief Returns the source file a locked release gives its package.
/// @param release Locked release.
/// @return The artifact: URL, file name, and SHA-256.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] SourceArtifact custom_release_artifact(const CustomRelease &release);

} // namespace alfs::core
