#pragma once

#include <nlohmann/json.hpp>

namespace alfs::core
{

/// @brief Book a package node was loaded from; serialized as its lowercase name.
enum class BookSource
{
    LFS,
    MLFS,
    BLFS,
    GLFS,
    SLFS,
    Custom
};

// NOLINTNEXTLINE(*-avoid-c-arrays): the macro declares the mapping table.
NLOHMANN_JSON_SERIALIZE_ENUM(BookSource, {{BookSource::LFS, "lfs"},
                                          {BookSource::MLFS, "mlfs"},
                                          {BookSource::BLFS, "blfs"},
                                          {BookSource::GLFS, "glfs"},
                                          {BookSource::SLFS, "slfs"},
                                          {BookSource::Custom, "custom"}})

} // namespace alfs::core
