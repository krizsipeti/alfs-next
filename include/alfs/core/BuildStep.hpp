#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace alfs::core
{

/// @brief Phase of a package build that a step belongs to (from the DocBook `remap`).
enum class CommandRole
{
    Configure,
    Build,
    Test,
    Install,
    PostInstall
};

// NOLINTNEXTLINE(*-avoid-c-arrays): the macro declares the mapping table.
NLOHMANN_JSON_SERIALIZE_ENUM(CommandRole, {{CommandRole::Configure, "configure"},
                                           {CommandRole::Build, "build"},
                                           {CommandRole::Test, "test"},
                                           {CommandRole::Install, "install"},
                                           {CommandRole::PostInstall, "post_install"}})

/// @brief One shell command block of a package build, run in the package's context.
struct BuildStep
{
    CommandRole role = CommandRole::Build;
    std::vector<std::string> commands;
    bool allow_failure = false;
    /// @brief Resume checkpoint unit (e.g. `package:<file>`); empty for none.
    std::string resume_unit;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BuildStep, role, commands, allow_failure,
                                                resume_unit)
};

} // namespace alfs::core
