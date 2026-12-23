#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The dependencies that a source tree's build files declare.
///
/// @details `custom-add` and `custom-update` read them from a downloaded release (through
/// `runner::inspect_source_archive`, which never extracts or runs anything) and map them to
/// packages with core::match_declared_dependencies() (DependencyMatch.hpp). The readers
/// are plain text scanners: they understand the quoting and comments of each language, but
/// evaluate nothing, so a declaration that a condition or a variable controls counts as
/// written.

namespace alfs::core
{

/// @brief How a build file names a dependency.
enum class DependencyKind : std::uint8_t
{
    /// @brief A pkg-config module: Meson's `dependency()`, `pkg_check_modules()`,
    ///        `PKG_CHECK_MODULES`.
    PkgConfig,
    /// @brief A CMake package: `find_package()`.
    CMake,
    /// @brief A library linked by name: `find_library()`, `AC_CHECK_LIB`.
    Library,
    /// @brief A program run while building: `find_program()`, `AC_PATH_PROG`.
    Program,
    /// @brief A Python distribution: the requirements of `pyproject.toml`.
    Python
};

/// @brief One dependency that a build file declares.
struct DeclaredDependency
{
    /// @brief How the build file names it.
    DependencyKind kind = DependencyKind::PkgConfig;
    /// @brief The name as written (`glib-2.0`, `ZLIB`, `requests`).
    std::string name;
    /// @brief The version condition as written (`>= 2.70`); empty for none.
    std::string version;
    /// @brief False when the build goes on without it: Meson's `required: false` or a feature
    ///        option, a not-found action that is no error, a CMake call without `REQUIRED`,
    ///        an environment marker, or a declaration in a test, example, or documentation
    ///        directory.
    bool required = true;
    /// @brief The file that declares it, relative to the top of the source tree.
    std::string file;
};

/// @brief Most dependency files read from one source tree.
inline constexpr std::size_t kDependencyFileLimit = 64;

/// @brief Returns the name of a dependency kind, as messages and the lock file write it.
/// @param kind Dependency kind.
/// @return `pkg-config`, `cmake`, `library`, `program`, or `python`.
/// @throws None.
[[nodiscard]] std::string_view dependency_kind_name(DependencyKind kind);

/// @brief Reads a dependency kind name.
/// @param name Name as dependency_kind_name() writes it.
/// @return The kind, or no value for an unknown name.
/// @throws None.
[[nodiscard]] std::optional<DependencyKind> parse_dependency_kind(std::string_view name);

/// @brief Tells whether a file of a source tree should be read for its dependencies.
///
/// @details The files are `meson.build`, `CMakeLists.txt`, `configure.ac`, `configure.in`,
/// and `pyproject.toml`, at the top of the tree or one directory below it, except in
/// directories of bundled code (`subprojects`, `third_party`, `thirdparty`, `3rdparty`,
/// `external`, `extern`, `vendor`, `deps`), whose dependencies are not the package's own.
///
/// @param path Path relative to the top of the tree, with `/` between its parts.
/// @return True for a file that scan_build_file() reads.
/// @throws None.
[[nodiscard]] bool is_dependency_file(std::string_view path);

/// @brief Reads the dependency declarations of one build file.
///
/// @details The file name selects the reader: `meson.build` (`dependency()`,
/// `find_library()`, `find_program()`), `CMakeLists.txt` (`find_package()`,
/// `pkg_check_modules()`, `pkg_search_module()`, `find_library()`, `find_program()`),
/// `configure.ac` or `configure.in` (`PKG_CHECK_MODULES`, `PKG_CHECK_EXISTS`,
/// `AC_CHECK_LIB`, `AC_PATH_PROG`, `AC_CHECK_PROG`, and their plural forms), and
/// `pyproject.toml` (the requirements of `[build-system]` and `[project]`). A name that
/// comes from a variable is left out.
///
/// @param path Path of the file relative to the top of the tree (see is_dependency_file()).
/// @param text Content of the file.
/// @return The declarations in file order; empty for a file no reader knows.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DeclaredDependency> scan_build_file(std::string_view path,
                                                              std::string_view text);

/// @brief Merges the declarations of a tree's files.
///
/// @details Names are compared without regard to case, and `_` and `.` count as `-` (so
/// `flit_core` and `flit-core` are one Python distribution). The first declaration of a
/// name gives its spelling, file, and version condition; it is required when any
/// declaration is.
///
/// @param declared Declarations of every file, in the order the files were read.
/// @return One declaration per kind and name, in the order of their first declaration.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DeclaredDependency>
merge_declared_dependencies(const std::vector<DeclaredDependency> &declared);

/// @brief Returns the key of a declaration that the custom packages lock records.
/// @param dependency The declaration.
/// @return `<kind>:<normal name>`, such as `pkg-config:glib-2.0` or `cmake:qt6`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string declared_dependency_key(const DeclaredDependency &dependency);

/// @brief Returns the form of a dependency name that comparisons use.
/// @param name Name as written.
/// @return The name in lower case, with `_` and `.` turned into `-`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string normal_dependency_name(std::string_view name);

} // namespace alfs::core
