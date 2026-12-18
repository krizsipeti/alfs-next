#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace alfs::core
{

/// @brief Dependency references of one package, grouped by book classification.
///
/// @details The `runtime_*` lists hold links marked `role="runtime"`
/// (BLFS "Postinstall" dependencies). They are scheduled with the package
/// but impose no build-order edge, because they only have to be present
/// once the package is installed.
struct DependencySet
{
    std::vector<std::string> required;
    std::vector<std::string> recommended;
    std::vector<std::string> optional;
    /// @brief Required post-install (runtime) dependencies.
    std::vector<std::string> runtime_required;
    /// @brief Recommended post-install (runtime) dependencies.
    std::vector<std::string> runtime_recommended;
    /// @brief Optional post-install (runtime) dependencies.
    std::vector<std::string> runtime_optional;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(DependencySet, required, recommended, optional,
                                                runtime_required, runtime_recommended,
                                                runtime_optional)
};

} // namespace alfs::core
