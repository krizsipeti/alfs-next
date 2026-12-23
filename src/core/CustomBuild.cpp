#include "alfs/core/CustomBuild.hpp"

#include "alfs/core/BuildStep.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Every build system with its recipe name, in the order messages list them.
constexpr std::array<std::pair<CustomBuildSystem, std::string_view>, 8> kBuildSystemNames = {{
    {CustomBuildSystem::Meson, "meson"},
    {CustomBuildSystem::CMake, "cmake"},
    {CustomBuildSystem::Autotools, "autotools"},
    {CustomBuildSystem::Autoreconf, "autoreconf"},
    {CustomBuildSystem::Make, "make"},
    {CustomBuildSystem::Python, "python"},
    {CustomBuildSystem::Perl, "perl"},
    {CustomBuildSystem::Cargo, "cargo"},
}};

/// @brief Ninja commands that build, test, and install the `build` directory.
constexpr std::string_view kNinjaBuild = "ninja -C build";
/// @brief Test command of the Ninja-based templates.
constexpr std::string_view kNinjaTest = "ninja -C build test";
/// @brief Install command of the Ninja-based templates.
constexpr std::string_view kNinjaInstall = "ninja -C build install";

/// @brief The commands of a template before the recipe's own ones are added.
struct TemplateCommands
{
    /// @brief Configure commands, run after the recipe's `pre_commands`.
    std::vector<std::string> configure;
    /// @brief Build command.
    std::string build;
    /// @brief Test command; empty when the build system has no usual test target.
    std::string test;
    /// @brief Install command.
    std::string install;
};

/// @brief Joins the configure arguments, each after a space.
/// @param arguments Arguments as written in the recipe.
/// @return The arguments with a leading space each; empty for no arguments.
/// @throws std::bad_alloc If memory runs out.
std::string joined_arguments(const std::vector<std::string> &arguments)
{
    std::string text;
    for (const std::string &argument : arguments)
        text += " " + argument;
    return text;
}

/// @brief Returns the template commands of a build system.
/// @param build Build settings (system and configure arguments).
/// @return The template's commands.
/// @throws std::bad_alloc If memory runs out.
TemplateCommands template_commands(const CustomBuild &build)
{
    const std::string args = joined_arguments(build.configure_args);
    switch (build.system)
    {
    case CustomBuildSystem::Meson:
        return {.configure = {"meson setup build --prefix=/usr --buildtype=release" + args},
                .build = std::string(kNinjaBuild),
                .test = std::string(kNinjaTest),
                .install = std::string(kNinjaInstall)};
    case CustomBuildSystem::CMake:
        return {.configure = {"cmake -S . -B build -G Ninja -D CMAKE_INSTALL_PREFIX=/usr "
                              "-D CMAKE_BUILD_TYPE=Release -W no-dev" +
                              args},
                .build = std::string(kNinjaBuild),
                .test = std::string(kNinjaTest),
                .install = std::string(kNinjaInstall)};
    case CustomBuildSystem::Autotools:
    case CustomBuildSystem::Autoreconf:
    {
        TemplateCommands commands{
            .configure = {}, .build = "make", .test = "make check", .install = "make install"};
        if (build.system == CustomBuildSystem::Autoreconf)
            commands.configure.emplace_back("autoreconf -fiv");
        commands.configure.push_back("./configure --prefix=/usr --sysconfdir=/etc "
                                     "--localstatedir=/var --disable-static" +
                                     args);
        return commands;
    }
    case CustomBuildSystem::Make:
        return {.configure = {},
                .build = "make" + args,
                .test = {},
                .install = "make" + args + " install"};
    case CustomBuildSystem::Python:
        return {.configure = {},
                .build = "pip3 wheel -w dist --no-build-isolation --no-deps --no-cache-dir" + args +
                         " \"$PWD\"",
                .test = {},
                .install = "pip3 install --no-index --find-links=dist --no-user dist/*.whl"};
    case CustomBuildSystem::Perl:
        return {.configure = {"perl Makefile.PL" + args},
                .build = "make",
                .test = "make test",
                .install = "make install"};
    case CustomBuildSystem::Cargo:
        // The crates come from the vendor step the loader adds (core::cargo_vendor_step()).
        return {.configure = {},
                .build = "cargo build --release --locked --offline" + args,
                .test = "cargo test --release --locked --offline" + args,
                .install = "cargo install --path . --root /usr --locked --offline --no-track "
                           "--target-dir target" +
                           args};
    }
    return {};
}

/// @brief Makes one build step.
/// @param role Role of the step.
/// @param commands Commands of the step.
/// @param allow_failure Whether a failure of the step is tolerated.
/// @return The step.
/// @throws None.
BuildStep make_step(CommandRole role, std::vector<std::string> commands, bool allow_failure)
{
    BuildStep step;
    step.role = role;
    step.commands = std::move(commands);
    step.allow_failure = allow_failure;
    return step;
}
} // namespace

std::string_view custom_build_system_name(CustomBuildSystem system)
{
    for (const auto &[candidate, name] : kBuildSystemNames)
    {
        if (candidate == system)
            return name;
    }
    return "autotools";
}

std::optional<CustomBuildSystem> parse_custom_build_system(std::string_view name)
{
    for (const auto &[system, candidate] : kBuildSystemNames)
    {
        if (candidate == name)
            return system;
    }
    return std::nullopt;
}

std::string custom_build_system_choices()
{
    std::string text;
    for (std::size_t index = 0; index < kBuildSystemNames.size(); ++index)
    {
        if (index > 0)
            text += index + 1 == kBuildSystemNames.size() ? ", or " : ", ";
        text += "'" + std::string(kBuildSystemNames[index].second) + "'";
    }
    return text;
}

std::vector<CustomBuildSystem> custom_build_systems()
{
    std::vector<CustomBuildSystem> systems;
    systems.reserve(kBuildSystemNames.size());
    for (const auto &[system, name] : kBuildSystemNames)
        systems.push_back(system);
    return systems;
}

std::vector<BuildStep> custom_build_steps(const CustomBuild &build)
{
    TemplateCommands commands = template_commands(build);
    std::vector<std::string> configure = build.pre_commands;
    configure.insert(configure.end(), commands.configure.begin(), commands.configure.end());
    std::vector<BuildStep> steps;
    if (!configure.empty())
        steps.push_back(make_step(CommandRole::Configure, std::move(configure), false));
    steps.push_back(make_step(CommandRole::Build, {std::move(commands.build)}, false));
    if (!commands.test.empty())
        steps.push_back(make_step(CommandRole::Test, {std::move(commands.test)}, true));
    steps.push_back(make_step(CommandRole::Install, {std::move(commands.install)}, false));
    if (!build.post_commands.empty())
        steps.push_back(make_step(CommandRole::PostInstall, build.post_commands, false));
    return steps;
}

std::string_view custom_build_tool(CustomBuildSystem system)
{
    if (system == CustomBuildSystem::CMake)
        return "cmake";
    return system == CustomBuildSystem::Cargo ? "rust" : "";
}

} // namespace alfs::core
