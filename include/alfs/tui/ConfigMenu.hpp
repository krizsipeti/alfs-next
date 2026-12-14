#pragma once
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"

#include <functional>
#include <string>
#include <vector>

namespace alfs::tui
{
/// @brief Presents the interactive package and distribution configuration interface.
class ConfigMenu
{
public:
    /// @brief Parses the base book (LFS or MLFS) that a configuration's profile builds on.
    using BaseBookLoader =
        std::function<std::vector<core::PackageNode>(const core::DistroConfig &config)>;

    /// @brief Runs the configuration menu and updates the supplied settings.
    ///
    /// @param config Configuration edited by the user.
    /// @param available_packages Parsed packages available for selection.
    /// @param placeholder_rules Aliases and defaults of book placeholders.
    /// @param load_base_book Re-parses the base book when the user switches
    ///        between LFS and MLFS; empty leaves the first tab unchanged.
    /// @param config_path Path of the loaded `distro.toml`; the Commands tab passes it to the
    ///        commands it runs.
    /// @param load_all_books Re-parses every configured book (base, BLFS, GLFS, SLFS, and the
    ///        custom file) after `fetch` ran from the Commands tab; empty reloads only the base
    ///        book.
    /// @return True when the user confirms the configuration.
    static bool
    run(core::DistroConfig &config, const std::vector<core::PackageNode> &available_packages,
        const core::PlaceholderRules &placeholder_rules, const BaseBookLoader &load_base_book = {},
        const std::string &config_path = "distro.toml", const BaseBookLoader &load_all_books = {});

private:
    /// @brief One configurator session (defined in src/tui/ConfigMenuDetail.hpp).
    class Session;
};
} // namespace alfs::tui
