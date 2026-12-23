#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CustomBuild.hpp"

#include <string>
#include <utility>
#include <vector>

#include "CatalogOptions.hpp"

namespace alfs::core
{

namespace
{
using namespace catalog_detail;

/// @brief Describes the `--file` option that names the custom packages file.
/// @return Advanced Path option without a default (the configuration's `[books].custom_file`).
/// @throws None.
OptionSpec custom_file_option()
{
    return path_option("file", 'f', "",
                       "Custom packages file (default: [books].custom_file of the configuration)",
                       true);
}

/// @brief Describes a Text option.
/// @param name Long name.
/// @param help Help text.
/// @param value_name Placeholder shown in the help, such as `ID`.
/// @param advanced Whether the menu folds the option away.
/// @return Text option without a default.
/// @throws None.
OptionSpec text_option(std::string name, std::string help, std::string value_name, bool advanced)
{
    OptionSpec option;
    option.name = std::move(name);
    option.type = OptionType::Text;
    option.help = std::move(help);
    option.value_name = std::move(value_name);
    option.advanced = advanced;
    return option;
}

/// @brief Describes the source options of `custom-add` that go into the source table.
/// @return `--branch`, `--series`, `--prerelease`, and `--tag-pattern`.
/// @throws None.
std::vector<OptionSpec> custom_source_options()
{
    OptionSpec branch = text_option(
        "branch",
        "Follow the newest commit of this branch of a Git repository instead of its releases",
        "BRANCH", true);
    branch.excludes = {"series", "prerelease", "tag-pattern"};
    return {branch,
            text_option("series", "Only follow releases of this series, such as 2 or 2.30",
                        "SERIES", true),
            flag_option("prerelease", "Also accept pre-releases (rc, beta, ...)", true),
            text_option("tag-pattern",
                        "Regular expression a release tag must match as a whole, with the "
                        "version in its first group",
                        "REGEX", true)};
}

/// @brief Builds the description of `custom-add`.
/// @return Options of `custom-add`.
/// @throws None.
CommandSpec make_custom_add_spec()
{
    OptionSpec url = text_option("url",
                                 "Address of the project: a GitHub, GitLab, or Codeberg "
                                 "repository, a SourceForge project, a download page, or a "
                                 "release archive",
                                 "URL", false);
    url.positional = true;
    url.required = true;
    OptionSpec build;
    build.name = "build";
    build.type = OptionType::Choice;
    for (const CustomBuildSystem system : custom_build_systems())
        build.choices.emplace_back(custom_build_system_name(system));
    build.help = "Build system of the recipe (default: detected from the release archive)";
    build.value_name = "SYSTEM";
    OptionSpec cache = source_cache_dir_option();
    cache.help = "Also keep the downloaded release in this directory for build and prefetch "
                 "(overrides [build].source_cache_dir)";
    std::vector<OptionSpec> options = {
        url,
        text_option("id", "Package ID (default: the repository or project name in lower case)",
                    "ID", false),
        text_option("name", "Name shown in the menu (default: the repository or project name)",
                    "NAME", true),
        build};
    for (OptionSpec &option : custom_source_options())
        options.push_back(std::move(option));
    options.push_back(flag_option("dry-run",
                                  "Show the recipe; write neither the custom packages file nor "
                                  "the lock"));
    options.push_back(custom_file_option());
    options.push_back(cache);
    options.push_back(config_option("Configuration naming the custom packages file"));
    return {.name = "custom-add",
            .summary = "Add a package that follows an upstream project: find its newest "
                       "release, tell its build system, map its dependencies, and write its recipe",
            .options = std::move(options)};
}

/// @brief Builds the description of `custom-update`.
/// @return Options of `custom-update`.
/// @throws None.
CommandSpec make_custom_update_spec()
{
    OptionSpec packages;
    packages.name = "packages";
    packages.type = OptionType::List;
    packages.help = "IDs of the tracked custom packages to update (default: all of them)";
    packages.value_name = "ID";
    packages.positional = true;
    OptionSpec check = flag_option(
        "check", "Only report newer upstream releases; download nothing and keep the lock");
    OptionSpec refresh = flag_option(
        "refresh", "Download the locked releases again and record their checksums anew", true);
    refresh.excludes = {"check"};
    OptionSpec cache = source_cache_dir_option();
    cache.help = "Also keep the downloaded sources in this directory for build and prefetch "
                 "(overrides [build].source_cache_dir)";
    return {.name = "custom-update",
            .summary = "Look up the newest upstream releases of the tracked custom packages and "
                       "record them in the lock",
            .options = {packages, check, refresh, custom_file_option(), cache,
                        config_option("Configuration naming the custom packages file")}};
}
} // namespace

const CommandSpec &custom_add_command_spec()
{
    static const CommandSpec spec = make_custom_add_spec();
    return spec;
}

const CommandSpec &custom_update_command_spec()
{
    static const CommandSpec spec = make_custom_update_spec();
    return spec;
}

} // namespace alfs::core
