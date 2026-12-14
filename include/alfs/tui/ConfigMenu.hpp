#pragma once
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"

#include <vector>

namespace alfs::tui
{
/// @brief Presents the interactive package and distribution configuration interface.
class ConfigMenu
{
public:
    /// @brief Runs the configuration menu and updates the supplied settings.
    ///
    /// @param config Configuration edited by the user.
    /// @param available_packages Parsed packages available for selection.
    /// @param placeholder_rules Aliases and defaults of book placeholders.
    /// @return True when the user confirms the configuration.
    static bool run(core::DistroConfig &config,
                    const std::vector<core::PackageNode> &available_packages,
                    const core::PlaceholderRules &placeholder_rules);

private:
    /// @brief One configurator session (defined in src/tui/ConfigMenuDetail.hpp).
    class Session;
};
} // namespace alfs::tui
