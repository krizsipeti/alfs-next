#pragma once

#include "alfs/core/DependencyScan.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @file
/// @brief Helpers shared by the build file readers of DependencyScan.cpp and
///        DependencyScanReaders.cpp (internal, not installed).

namespace alfs::core::detail
{

/// @brief Returns text in lower case (ASCII).
/// @param text Text.
/// @return The text with every ASCII letter in lower case.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string lower_text(std::string_view text);

/// @brief Removes white space from both ends of text.
/// @param text Text.
/// @return The text without leading and trailing white space.
/// @throws None.
[[nodiscard]] std::string_view trim_text(std::string_view text);

/// @brief Tells whether a character can start an identifier of Meson, CMake, or M4.
/// @param ch Character.
/// @return True for an ASCII letter or `_`.
/// @throws None.
[[nodiscard]] bool is_identifier_start(char ch);

/// @brief Tells whether a character can continue an identifier.
/// @param ch Character.
/// @return True for an ASCII letter, digit, or `_`.
/// @throws None.
[[nodiscard]] bool is_identifier_char(char ch);

/// @brief Tells whether a dependency name is written out rather than made from variables.
/// @param name Name as read from a build file.
/// @return False for an empty name, one with `$` or `@` (a variable or substitution), a `/`
///         (a path), white space, or a control character.
/// @throws None.
[[nodiscard]] bool is_literal_name(std::string_view name);

/// @brief Splits a pkg-config module list into modules and their version conditions.
///
/// @details Modules are separated by white space or commas; a condition follows its module
/// with or without spaces (`glib-2.0 >= 2.56`, `glib-2.0>=2.56`).
///
/// @param list Module list such as `glib-2.0 >= 2.56 gio-2.0`.
/// @return Each module name with its condition (empty for none).
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> module_specs(std::string_view list);

/// @brief Reads the declarations of a `meson.build` file.
/// @param file Path of the file in the tree.
/// @param text Content of the file.
/// @return `dependency()`, `find_library()`, and `find_program()` calls whose first argument is
///         a string, in file order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DeclaredDependency> scan_meson(std::string_view file,
                                                         std::string_view text);

/// @brief Reads the declarations of a `CMakeLists.txt` file.
/// @param file Path of the file in the tree.
/// @param text Content of the file.
/// @return `find_package()`, `pkg_check_modules()`, `pkg_search_module()`, `find_library()`,
///         and `find_program()` calls, in file order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DeclaredDependency> scan_cmake(std::string_view file,
                                                         std::string_view text);

/// @brief Reads the declarations of a `configure.ac` or `configure.in` file.
/// @param file Path of the file in the tree.
/// @param text Content of the file.
/// @return `PKG_CHECK_MODULES`, `PKG_CHECK_EXISTS`, `AC_CHECK_LIB`, and the program checks, in
///         file order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<DeclaredDependency> scan_autoconf(std::string_view file,
                                                            std::string_view text);

} // namespace alfs::core::detail
