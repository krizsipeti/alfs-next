#pragma once
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Config.hpp"
#include <filesystem>
#include <vector>
#include <map>

namespace alfs::parser
{

    /// @brief Describes a two-pass rewrite that breaks a dependency cycle.
    struct CycleBreakRule
    {
        std::string target;
        std::string before;
        std::string pass1_id;
        std::vector<std::string> extra_configure_flags;
    };

    /// @brief Resolves cross-book dependencies and produces deterministic package order.
    class DependencyResolver
    {
    public:
        /// @brief Loads two-pass dependency rules from a TOML file.
        ///
        /// @param toml_path Path to the cycle-breaker rules file.
        /// @throws std::runtime_error If the rules file cannot be parsed.
        void load_cycle_breakers(const std::filesystem::path &toml_path);

        /// @brief Resolves dependencies and produces a topological build plan.
        ///
        /// @param all_nodes Package nodes loaded from the books.
        /// @param config Profile and package-selection settings.
        /// @return Plan containing selected packages and their resolved direct dependencies.
        /// @throws std::runtime_error If a dependency is missing, the profile is invalid, or a hard cycle exists.
        core::BuildPlan resolve(
            const std::vector<core::PackageNode> &all_nodes,
            const core::DistroConfig &config) const;

    private:
        std::vector<CycleBreakRule> cycle_rules_;
    };

} // namespace alfs::parser
