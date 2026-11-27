#pragma once
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Config.hpp"
#include <filesystem>
#include <vector>
#include <map>

namespace alfs::parser
{

    struct CycleBreakRule
    {
        std::string target;
        std::string before;
        std::string pass1_id;
        std::vector<std::string> extra_configure_flags;
    };

    class DependencyResolver
    {
    public:
        void load_cycle_breakers(const std::filesystem::path &toml_path);

        core::BuildPlan resolve(
            const std::vector<core::PackageNode> &all_nodes,
            const core::DistroConfig &config) const;

    private:
        std::vector<CycleBreakRule> cycle_rules_;
    };

} // namespace alfs::parser
