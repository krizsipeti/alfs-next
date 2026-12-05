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

        /// @brief Függőségek feloldásával topologikus build-tervet készít.
        ///
        /// @param all_nodes A betöltött könyvekből származó csomópontok.
        /// @param config Profil- és csomagválasztási beállítások.
        /// @return A kiválasztott csomagokat és feloldott közvetlen függőségeiket tartalmazó terv.
        /// @throws std::runtime_error Hiányzó függőség, érvénytelen profil vagy hard ciklus esetén.
        core::BuildPlan resolve(
            const std::vector<core::PackageNode> &all_nodes,
            const core::DistroConfig &config) const;

    private:
        std::vector<CycleBreakRule> cycle_rules_;
    };

} // namespace alfs::parser
