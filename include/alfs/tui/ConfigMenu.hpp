#pragma once
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include <vector>

namespace alfs::tui
{
    class ConfigMenu
    {
    public:
        static bool run(core::DistroConfig &config, const std::vector<core::PackageNode> &available_packages);
    };
} // namespace alfs::tui
