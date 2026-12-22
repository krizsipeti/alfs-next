#pragma once

#include "alfs/core/BuildPlan.hpp"

#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
/// @brief Adds flags to the first `./configure` call of a shell command block.
///
/// @details Matches `./configure` also inside `../configure`. Flags the call
/// already holds are skipped; the rest go at the end of the call's simple
/// command, before a trailing line continuation's newline. The optional-flag
/// rules and the arch rules (ArchRules) share it.
///
/// @param command Shell command block to change.
/// @param flags Flags to add.
/// @return True when @p command changed.
/// @throws std::bad_alloc If the command cannot grow.
[[nodiscard]] bool add_configure_flags(std::string &command, const std::vector<std::string> &flags);

/// @brief Tells whether a `cmake` call configures a project (and so may download).
///
/// @details Reads the arguments of the simple command that follows the `cmake`
/// word (up to an unquoted newline that is not a line continuation, `;`, `|`,
/// `&`, `)`, or a backquote). The call does not configure when one of them is a
/// non-configure mode: `--build`, `--install`, `--open`, `--workflow`,
/// `--find-package`, `--list-presets`, `--version`, `--help` (also as
/// `--name=value`, and the `--help-*` variants), `-E`, or `-P`. Everything else,
/// `cmake --preset NAME` included, configures. This is the one place both the
/// optional-flag rules and the runner's offline flags decide it. A call
/// without arguments (`cmake && ...`) does not configure.
///
/// @param command Shell command text.
/// @param arguments_start Offset just after the `cmake` word.
/// @return True for a configure call.
/// @throws None.
[[nodiscard]] bool is_cmake_configure_call(std::string_view command, std::size_t arguments_start);

/// @brief Finds the next CMake *configure* invocation in a shell command.
///
/// @details Matches `cmake` only as a standalone word in command position
/// (see is_command_position(): not `which cmake`, not in comments, quotes,
/// or here-document bodies) that is followed by whitespace. Calls in a non-configure mode (see
/// is_cmake_configure_call()) are skipped, as are words such as
/// `extra-cmake-modules` and paths such as `/usr/lib/cmake`.
///
/// @param command Shell command text to scan.
/// @param from First offset to inspect.
/// @return Offset of the matching `cmake` word, or `std::string_view::npos`.
/// @throws None.
[[nodiscard]] std::size_t find_cmake_configure_invocation(std::string_view command,
                                                          std::size_t from = 0);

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

/// @brief Makes a dependency the book lists as recommended or optional a required one.
///
/// @details For book errors: a package whose build fails without a dependency
/// the book does not require (libass needs HarfBuzz since 0.15.0), or whose
/// install commands use a dependency the book lists only for run time
/// (docbook-xsl registers its catalog with libxml2's `xmlcatalog`).
struct RequiredDependencyRule
{
    /// @brief Package node ID whose dependency is corrected.
    std::string package;
    /// @brief Dependency as the book references it (an XML ID such as `harfbuzz`).
    std::string dependency;
    /// @brief Why the dependency is required, for the rules file reader.
    std::string reason;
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

    /// @brief Moves each `[[require]]` dependency into the required list of its package.
    ///
    /// @details Runs before dependency resolution, so the dependency is scheduled and
    /// ordered first like any required one. The dependency leaves the recommended,
    /// optional, and run-time lists; a package that is not loaded is left alone.
    ///
    /// @param nodes Package nodes by node ID.
    /// @throws None.
    void require_dependencies(std::map<std::string, PackageNode> &nodes) const;

    /// @brief Returns the `[[require]]` rules.
    /// @return Rules in file order.
    /// @throws None.
    [[nodiscard]] const std::vector<RequiredDependencyRule> &required_dependencies() const
    {
        return required_;
    }

private:
    std::vector<OptionalFlagRule> rules_;
    std::vector<RequiredDependencyRule> required_;
};
} // namespace alfs::core
