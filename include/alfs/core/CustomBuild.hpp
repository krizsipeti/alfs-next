#pragma once

#include "alfs/core/BuildStep.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Build systems whose commands a custom package recipe can leave to a template
///        (`build = "<name>"`).
enum class CustomBuildSystem : std::uint8_t
{
    /// @brief `meson.build`: `meson setup`, then `ninja`.
    Meson,
    /// @brief `CMakeLists.txt`: `cmake` with the Ninja generator, then `ninja`.
    CMake,
    /// @brief A shipped `configure` script: `./configure`, then `make`.
    Autotools,
    /// @brief `configure.ac` without a `configure` script, as in a Git tag archive:
    ///        `autoreconf -fiv` first, then as Autotools.
    Autoreconf,
    /// @brief A plain `Makefile`: `make` and `make install` with the recipe's variables.
    Make,
    /// @brief `pyproject.toml` or `setup.py`: a wheel built and installed with `pip3`.
    Python,
    /// @brief `Makefile.PL`: `perl Makefile.PL`, then `make`.
    Perl,
    /// @brief `Cargo.toml` with `Cargo.lock`: the locked crates unpacked into `vendor`
    ///        (core::cargo_vendor_step()), then `cargo build` and `cargo install` offline.
    Cargo,
};

/// @brief The build settings of a recipe whose commands come from a template.
struct CustomBuild
{
    /// @brief Build system whose template gives the commands.
    CustomBuildSystem system = CustomBuildSystem::Autotools;
    /// @brief Arguments added to the configure command (`meson setup`, `cmake`,
    ///        `./configure`, `perl Makefile.PL`), to both `make` calls of `make`, or to
    ///        `pip3 wheel` of `python`; shell text, inserted as written.
    std::vector<std::string> configure_args;
    /// @brief Commands run in the source tree before the configure command, such as a
    ///        `sed` fix.
    std::vector<std::string> pre_commands;
    /// @brief Commands run after the install command, such as installing a configuration
    ///        file.
    std::vector<std::string> post_commands;
};

/// @brief Returns the name of a build system as written in a recipe (`build = "meson"`).
/// @param system Build system.
/// @return `meson`, `cmake`, `autotools`, `autoreconf`, `make`, `python`, or `perl`.
/// @throws None.
[[nodiscard]] std::string_view custom_build_system_name(CustomBuildSystem system);

/// @brief Reads the name of a build system.
/// @param name Name as written in a recipe or given on the command line.
/// @return The build system; no value for an unknown name.
/// @throws None.
[[nodiscard]] std::optional<CustomBuildSystem> parse_custom_build_system(std::string_view name);

/// @brief Lists the build system names for messages.
/// @return `'meson', 'cmake', ..., or 'perl'`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string custom_build_system_choices();

/// @brief Returns every build system, in the order of custom_build_system_choices().
/// @return The build systems.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<CustomBuildSystem> custom_build_systems();

/// @brief Returns the build steps of a recipe's template.
///
/// @details The steps follow the BLFS conventions (`/usr` prefix, release builds, no
/// static libraries for Autotools) and run in the extracted source tree:
/// - Configure: the recipe's `pre_commands`, then the configure command with
///   `configure_args` (none for `make` and `python`);
/// - Build: `ninja -C build`, `make`, or `pip3 wheel`;
/// - Test (failure-tolerant, run only with tests enabled): `ninja -C build test`,
///   `make check`, or `make test` (none for `make` and `python`);
/// - Install: `ninja -C build install`, `make install`, or `pip3 install` of the wheel;
/// - PostInstall: the recipe's `post_commands`, when it has any.
///
/// @param build Build settings of the recipe.
/// @return The steps in order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<BuildStep> custom_build_steps(const CustomBuild &build);

/// @brief Returns the package a template needs beyond the base system.
/// @param system Build system.
/// @return `cmake` for CMake and `rust` for Cargo (resolved like any unprefixed
///         dependency); empty for the others, whose tools (Meson, Ninja, Autotools, pip,
///         Perl) LFS installs.
/// @throws None.
[[nodiscard]] std::string_view custom_build_tool(CustomBuildSystem system);

} // namespace alfs::core
