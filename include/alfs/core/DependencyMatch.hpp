#pragma once

#include "alfs/core/DependencyScan.hpp"
#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @file
/// @brief Maps the dependencies a release declares (DependencyScan.hpp) to loaded packages.

namespace alfs::core
{

/// @brief The names that build files give dependencies whose packages the name alone does not
///        lead to (`rules/dependency_names.toml`).
///
/// @details Each kind has a table (`[pkg-config]`, `[cmake]`, `[library]`, `[program]`,
/// `[python]`) that maps a name to the page ID of the package in the books (`"gio-2.0" =
/// "glib2"`), or to an empty string for what the base system or the C library provides
/// (`"Threads" = ""`). Names are compared as normal_dependency_name() writes them.
class DependencyNameRules
{
public:
    /// @brief Reads the rules from a file.
    /// @param path Rules file.
    /// @return The rules.
    /// @throws std::runtime_error If the file cannot be read, is not valid TOML, or has an
    ///         unknown table or a value that is not a string.
    [[nodiscard]] static DependencyNameRules load(const std::filesystem::path &path);

    /// @brief Reads the rules from text.
    /// @param text TOML text.
    /// @param source_name Name of the text in messages, such as its path.
    /// @return The rules.
    /// @throws std::runtime_error If the text is not valid TOML or has an unknown table or a
    ///         value that is not a string.
    [[nodiscard]] static DependencyNameRules parse(std::string_view text,
                                                   std::string_view source_name);

    /// @brief Looks up the package that a name stands for.
    /// @param kind How the build file names the dependency.
    /// @param name Name as written.
    /// @return The page ID of the package (`glib2`); an empty string for the base system or
    ///         the C library; no value when the rules do not name it.
    /// @throws std::bad_alloc If memory runs out.
    [[nodiscard]] std::optional<std::string> lookup(DependencyKind kind,
                                                    std::string_view name) const;

    /// @brief Returns the number of names the rules know.
    /// @return The number of names over every kind.
    /// @throws None.
    [[nodiscard]] std::size_t size() const noexcept { return names_.size(); }

private:
    /// @brief Page IDs by kind and normal name.
    std::map<std::pair<DependencyKind, std::string>, std::string> names_;
};

/// @brief What a declared dependency was mapped to.
struct DependencyMatch
{
    /// @brief The declaration.
    DeclaredDependency declared;
    /// @brief Node ID of the package that provides it (`blfs:glib2`, `custom:foo`); empty when
    ///        it is part of the base system or no loaded package was found.
    std::string node_id;
    /// @brief True when the base system (LFS or MLFS) or the C library provides it, so the
    ///        recipe needs no dependency for it.
    bool base_system = false;
};

/// @brief Maps declared dependencies to the loaded packages.
///
/// @details A rule of @p rules decides first. Otherwise the name is compared with the page
/// IDs of the loaded packages, then with their names and, last, with the names of their
/// source archives and group members (`libX11` of the Xorg Libraries); each in its plain
/// spelling first, then without its version suffix (`glib-2.0` → `glib2`, `glib`), without
/// `+` (`gtk+-3.0` → `gtk3`), and with or without a `lib` prefix (`libcurl` → `curl`, `x11`
/// → `libx11`). When several books have the name, LFS and MLFS (the base system) win, then
/// BLFS, GLFS, SLFS, and the custom packages. Packages that cannot be built (sections without
/// commands) are never matched.
///
/// @param declared Merged declarations (merge_declared_dependencies()).
/// @param packages Loaded nodes of the configured books and the custom packages.
/// @param rules Name rules.
/// @param self_node_id Node ID of the package whose dependencies these are; never matched.
/// @return One match per declaration, in the same order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DependencyMatch>
match_declared_dependencies(const std::vector<DeclaredDependency> &declared,
                            const std::vector<PackageNode> &packages,
                            const DependencyNameRules &rules, std::string_view self_node_id);

} // namespace alfs::core
