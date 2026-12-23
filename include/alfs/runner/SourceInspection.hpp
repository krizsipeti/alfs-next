#pragma once

#include "alfs/core/BuildSystemGuess.hpp"

#include <cstdint>
#include <filesystem>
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
};

/// @brief Reads the top of a source archive and guesses its build system.
///
/// @details The archive is only read, never extracted: the member list gives the
/// top-level files, and the few files the guess needs (`pyproject.toml`, the Makefile)
/// are read when they are regular files of at most kInspectedFileLimit bytes. The
/// archive comes from an upstream, so nothing in it is run.
///
/// @param archive Source archive, such as a downloaded release.
/// @return What the archive tells.
/// @throws std::runtime_error If the archive cannot be read.
[[nodiscard]] SourceInspection inspect_source_archive(const std::filesystem::path &archive);

} // namespace alfs::runner
