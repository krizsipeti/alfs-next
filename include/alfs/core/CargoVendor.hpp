#pragma once

#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The crates of a Rust package, downloaded before its offline build.
///
/// @details A Cargo build fetches its crates from crates.io, which the offline build
/// sandbox refuses. `Cargo.lock` names every crate with its SHA-256, so `custom-add` and
/// `custom-update` read it from the release archive and record the crates in the lock; the
/// loader makes each crate an ordinary artifact (downloaded and verified before the build
/// like any source) and adds a step that unpacks them into a `vendor` directory that
/// Cargo's source replacement reads.

namespace alfs::core
{

/// @brief One crate of crates.io that a package's `Cargo.lock` pins.
struct VendoredCrate
{
    /// @brief Crate name, such as `serde`.
    std::string name;
    /// @brief Exact version, such as `1.0.219`.
    std::string version;
    /// @brief SHA-256 of the `.crate` file, from `Cargo.lock`.
    std::string sha256;

    /// @brief Compares every field.
    /// @param other Crate to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const VendoredCrate &other) const = default;
};

/// @brief Reads the crates.io crates of a `Cargo.lock`.
///
/// @details Packages without a `source` are the project's own (workspace members) and are
/// left out. A crate from another registry or a Git repository cannot be pinned by its
/// checksum and is refused.
///
/// @param text Content of `Cargo.lock`.
/// @return The crates, sorted by name and version.
/// @throws std::runtime_error If the text is not valid TOML, a crate has an invalid name,
///         version, or checksum, or a crate comes from anywhere but crates.io.
[[nodiscard]] std::vector<VendoredCrate> parse_cargo_lock(std::string_view text);

/// @brief Writes a crate as the custom packages lock records it.
/// @param crate Crate.
/// @return `<name>@<version>:<sha256>`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string vendored_crate_key(const VendoredCrate &crate);

/// @brief Reads a crate written by vendored_crate_key().
/// @param key Text from the lock.
/// @return The crate, or no value when the text is not a valid key.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::optional<VendoredCrate> parse_vendored_crate_key(std::string_view key);

/// @brief Returns the artifact of a crate.
/// @param crate Crate.
/// @return `https://static.crates.io/crates/<name>/<name>-<version>.crate` as
///         `<name>-<version>.crate` with the crate's SHA-256.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] SourceArtifact crate_artifact(const VendoredCrate &crate);

/// @brief Returns the step that unpacks the crates for an offline Cargo build.
///
/// @details Run in the package's source directory, with the crate files in the sources
/// directory above it: each crate is unpacked into `vendor/<name>-<version>` with the
/// `.cargo-checksum.json` Cargo checks, and `.cargo/config.toml` gets the source
/// replacement of crates.io by that directory.
///
/// @param crates Crates of the package.
/// @return A configure step.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] BuildStep cargo_vendor_step(const std::vector<VendoredCrate> &crates);

} // namespace alfs::core
