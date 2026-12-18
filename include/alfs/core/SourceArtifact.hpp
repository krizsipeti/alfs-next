#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace alfs::core
{

/// @brief Source archive or patch downloaded for a package, with its checksum.
struct SourceArtifact
{
    std::string url;
    std::string filename;
    /// @brief Checksum algorithm (`md5` or `sha256`); empty when unknown.
    std::string hash_algo;
    std::string checksum;
    bool is_patch = false;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(SourceArtifact, url, filename, hash_algo, checksum, is_patch)
};

} // namespace alfs::core
