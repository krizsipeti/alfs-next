#pragma once

#include "alfs/core/PackageNode.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace alfs::core
{
    /// @brief Declares configure flags to use when an optional package is absent.
    struct OptionalFlagRule
    {
        /// @brief Package node ID affected by this rule.
        std::string package;
        /// @brief Whether the corresponding pass-one node also matches.
        bool match_pass1 = true;
        /// @brief Optional dependency whose absence activates the rule.
        std::string when_missing;
        /// @brief Flags for Meson setup commands.
        std::vector<std::string> meson_flags;
        /// @brief Flags for Autoconf configure commands.
        std::vector<std::string> configure_flags;
        /// @brief Flags for CMake configure commands.
        std::vector<std::string> cmake_flags;
        /// @brief Selects the first configure command or every configure command.
        std::string configure_target = "primary";
    };

    /// @brief Loads and applies declarative optional-dependency configure rules.
    class OptionalFlagRules
    {
    public:
        /// @brief Loads optional flag entries from TOML, returning empty when absent.
        /// @param toml_path TOML file to read.
        /// @return Parsed optional flag rules.
        /// @throws std::runtime_error If TOML is invalid or configure_target is unsupported.
        static OptionalFlagRules load_from_file(const std::filesystem::path &toml_path);

        /// @brief Adds matching configure flags to selected nodes in a build plan.
        /// @param plan Plan whose command steps are updated in place.
        /// @return None.
        /// @throws None.
        void apply(BuildPlan &plan) const;

    private:
        std::vector<OptionalFlagRule> rules_;
    };
}
