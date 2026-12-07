#pragma once

#include "alfs/runner/Executor.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>

namespace alfs::runner
{
    /// @brief Applies configured optimization flags consistently to eligible package nodes.
    class OptimizationPolicy
    {
    public:
        /// @brief Loads an optional package blacklist when any optimization flag is set.
        ///
        /// @param options Build options containing flags and the blacklist path.
        /// @throws std::runtime_error If an active blacklist cannot be loaded or validated.
        explicit OptimizationPolicy(const BuildOptions &options);

        /// @brief Adds eligible optimization flags to a copy of the package node.
        ///
        /// @param node Package node being hashed and executed.
        /// @return Effective node copy when flags apply, or no value when unchanged.
        /// @throws None.
        [[nodiscard]] std::optional<core::PackageNode> apply(
            const core::PackageNode &node) const;

    private:
        std::set<std::string> blacklist_;
        std::map<std::string, std::string> flags_;
    };
} // namespace alfs::runner
