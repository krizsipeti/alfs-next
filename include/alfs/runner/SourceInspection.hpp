#pragma once

#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CargoVendor.hpp"
#include "alfs/core/DependencyScan.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace alfs::runner
{

/// @brief Largest file inspect_source_archive() reads from an archive.
inline constexpr std::uint64_t kInspectedFileLimit = std::uint64_t{1024} * 1024;

/// @brief What a source archive tells about how to build it.
struct SourceInspection
{
    /// @brief The directory every member lies in; empty when files are at the archive's top.
    std::string top_directory;
    /// @brief Names of the regular files at the top of the source tree, sorted.
    std::vector<std::string> top_files;
    /// @brief The build system guessed from those files.
    core::BuildSystemGuess build;
    /// @brief The build files read for dependencies (core::is_dependency_file()), relative to
    ///        the top of the tree: the top's first, at most core::kDependencyFileLimit.
    std::vector<std::string> dependency_files;
    /// @brief The dependencies those files declare, merged
    ///        (core::merge_declared_dependencies()).
    std::vector<core::DeclaredDependency> dependencies;
    /// @brief The crates.io crates of the top-level `Cargo.lock` (core::parse_cargo_lock());
    ///        no value when the tree has none or it could not be read (#crates_error).
    std::optional<std::vector<core::VendoredCrate>> crates;
    /// @brief Why the top-level `Cargo.lock` gives no crates: missing, too large, or refused
    ///        by core::parse_cargo_lock(); empty when #crates has a value.
    std::string crates_error;
};

/// @brief Reads the top of a source archive, guesses its build system, and reads the
///        dependencies its build files declare.
///
/// @details The archive is only read, never extracted: the member list gives the
/// top-level files, and the few files the guess needs (`pyproject.toml`, the Makefile)
/// and the dependency files (core::is_dependency_file()) are read when they are regular
/// files of at most kInspectedFileLimit bytes, and so is a top-level `Cargo.lock`. The
/// archive comes from an upstream, so nothing in it is run.
///
/// @param archive Source archive, such as a downloaded release.
/// @return What the archive tells.
/// @throws std::runtime_error If the archive cannot be read.
[[nodiscard]] SourceInspection inspect_source_archive(const std::filesystem::path &archive);

} // namespace alfs::runner
