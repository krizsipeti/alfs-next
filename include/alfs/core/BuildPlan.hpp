#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>

namespace alfs::core
{

    void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path);
    BuildPlan load_build_plan(const std::filesystem::path &path);

} // namespace alfs::core
