#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>

namespace alfs::core
{

    /// @brief Könyvtáras build-tervet manifestbe és sorszámozott node-fájlokba ment.
    ///
    /// @param plan A mentendő, végrehajtási sorrenddel rendelkező terv.
    /// @param path A build-terv kimeneti könyvtára.
    /// @throws std::runtime_error Ha könyvtár vagy tervfájl nem írható.
    void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path);

    /// @brief Könyvtáras manifestből és node-fájlokból visszaállítja a tervet.
    ///
    /// @param path A build-terv könyvtára.
    /// @return A teljes, végrehajtható build-terv.
    /// @throws std::runtime_error Ha a manifest vagy bármelyik node-fájl hibás vagy hiányzik.
    BuildPlan load_build_plan(const std::filesystem::path &path);

} // namespace alfs::core
