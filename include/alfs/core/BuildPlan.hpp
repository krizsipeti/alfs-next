#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>

namespace alfs::core
{

    /// @brief Saves a directory-based build plan as a manifest and numbered node files.
    ///
    /// @param plan Build plan with execution order to save.
    /// @param path Output directory for the build plan.
    /// @throws std::runtime_error If the directory or plan file cannot be written.
    void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path);

    /// @brief Loads a build plan from a directory manifest and node files.
    ///
    /// @param path Directory containing the build plan.
    /// @return Fully restored build plan.
    /// @throws std::runtime_error If the manifest or a node file is invalid or missing.
    BuildPlan load_build_plan(const std::filesystem::path &path);

} // namespace alfs::core
