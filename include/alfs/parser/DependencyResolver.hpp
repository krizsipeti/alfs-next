#pragma once
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/OptionalFlagRules.hpp"
#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace alfs::parser
{

/// @brief Describes a two-pass rewrite that breaks a dependency cycle.
///
/// @details Supports configure-tool flags and a legacy fallback list.
/// @throws None.
struct CycleBreakRule
{
    /// @brief Package that uses the reduced pass-1 build of `before`.
    std::string target;
    /// @brief Package split into a pass-1 build (without its recommended and
    ///        optional dependencies) and a full rebuild after `target`.
    std::string before;
    /// @brief Node id of the pass-1 build, ending in `-pass1`.
    std::string pass1_id;
    /// @brief Packages on the cycle between `before` and `target`, in order:
    ///        `before` references `via[0]`, each entry the next, and the last one
    ///        `target`. Empty when `before` references `target` directly.
    std::vector<std::string> via;
    /// @brief Additional flags for an autotools ./configure invocation.
    std::vector<std::string> configure_flags;
    /// @brief Additional flags for a meson setup invocation.
    std::vector<std::string> meson_flags;
    /// @brief Additional flags for a cmake configure invocation.
    std::vector<std::string> cmake_flags;
    /// @brief Legacy flags used when the detected tool has no specific flags.
    std::vector<std::string> extra_configure_flags;
    /// @brief Selects whether configure flags apply to the primary or every invocation.
    std::string configure_target = "primary";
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

    /// @brief Loads conditional optional-dependency configure rules.
    /// @param toml_path TOML rules file path.
    /// @throws std::runtime_error If the file contains invalid TOML or settings.
    void load_optional_flag_rules(const std::filesystem::path &toml_path);

    /// @brief Resolves dependencies and produces a topological build plan.
    ///
    /// @param all_nodes Package nodes loaded from the books.
    /// @param config Profile and package-selection settings.
    /// @return Plan containing selected packages and their resolved direct dependencies.
    /// @throws std::runtime_error If a dependency is missing, the profile is invalid, or a hard
    /// cycle exists.
    core::BuildPlan resolve(const std::vector<core::PackageNode> &all_nodes,
                            const core::DistroConfig &config) const;

private:
    /// @brief One `resolve` call (defined in DependencyResolver.cpp).
    class Resolution;

    std::vector<CycleBreakRule> cycle_rules_;
    alfs::core::OptionalFlagRules optional_flag_rules_;
};

} // namespace alfs::parser
