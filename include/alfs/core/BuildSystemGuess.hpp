#pragma once

#include "alfs/core/CustomBuild.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Reads a file at the top of a source tree for guess_build_system().
///
/// The argument is the file's name relative to the top of the tree; the result is its
/// content, or no value when it is missing, not a regular file, or too large to read.
using SourceFileReader = std::function<std::optional<std::string>(std::string_view name)>;

/// @brief What the top of a source tree tells about how to build it.
struct BuildSystemGuess
{
    /// @brief The build system; no value when no known one fits.
    std::optional<CustomBuildSystem> system;
    /// @brief The file the guess rests on, such as `meson.build`; empty without a guess.
    std::string evidence;
    /// @brief Configure arguments the template needs for this tree (`PREFIX=/usr` for a
    ///        plain Makefile).
    std::vector<std::string> configure_args;
    /// @brief Things the user should know: files of other build systems, ecosystems the
    ///        offline build cannot fetch for (Cargo, Go, npm), a Makefile that names no
    ///        installation prefix.
    std::vector<std::string> notes;
};

/// @brief Guesses the build system of a source tree from the files at its top.
///
/// @details The first match wins:
/// 1. `pyproject.toml` with a `[build-system]` or `[project]` table: `python` (also for
///    Meson- or CMake-based Python packages, which pip builds through their backend);
/// 2. `meson.build`: `meson`;
/// 3. `configure`: `autotools` (a release tarball whose maintainers generated it, even
///    beside a `CMakeLists.txt`);
/// 4. `CMakeLists.txt`: `cmake`;
/// 5. `configure.ac` or `configure.in`: `autoreconf` (a Git tag archive);
/// 6. `setup.py`: `python`;
/// 7. `Makefile.PL`: `perl`;
/// 8. `GNUmakefile`, `makefile`, or `Makefile`: `make`, with `PREFIX=/usr` or
///    `prefix=/usr` as the Makefile spells its prefix variable (`PREFIX=/usr` and a note
///    when it has neither).
///
/// `Cargo.toml`, `go.mod`, and `package.json` add a note, since their dependencies are
/// downloaded while building, which the offline sandbox refuses. Other known build files
/// (`build.zig`, `SConstruct`, `wscript`, `Build.PL`) are named in a note when nothing else
/// fits.
///
/// @param top_files Names of the regular files at the top of the tree.
/// @param read_file Reads `pyproject.toml` or the Makefile when the guess needs them.
/// @return The guess.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] BuildSystemGuess guess_build_system(const std::vector<std::string> &top_files,
                                                  const SourceFileReader &read_file);

/// @brief Tells whether a source tree has a file its build system needs.
/// @param system Build system of a recipe.
/// @param top_files Names of the regular files at the top of the tree.
/// @return True when one of the files guess_build_system() takes for @p system is there
///         (`pyproject.toml` or `setup.py` for `python`).
/// @throws None.
[[nodiscard]] bool has_build_files(CustomBuildSystem system,
                                   const std::vector<std::string> &top_files);

} // namespace alfs::core
