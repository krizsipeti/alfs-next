#include "alfs/tui/CustomPackageInfo.hpp"

#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"

#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace alfs::tui
{

namespace
{
/// @brief Describes where the releases of a source come from.
/// @param source Source settings.
/// @return `github owner/name`, `sourceforge project/path`, `git URL (branch b)`, or
///         `html URL`, with the series when the source stays on one.
/// @throws std::bad_alloc If memory runs out.
std::string source_text(const core::CustomSource &source)
{
    std::string text(core::custom_source_type_name(source.type));
    text += ' ';
    switch (source.type)
    {
    case core::CustomSourceType::GitHub:
        text += source.repo;
        break;
    case core::CustomSourceType::SourceForge:
        text += source.project;
        if (!source.path.empty())
            text += "/" + source.path;
        break;
    case core::CustomSourceType::Git:
    case core::CustomSourceType::Html:
        text += source.url;
        break;
    }
    if (!source.branch.empty())
        text += " (branch " + source.branch + ")";
    if (!source.series.empty())
        text += " (series " + source.series + ")";
    return text;
}

/// @brief Describes a locked release.
/// @param release Lock entry.
/// @return `2.4.1 (tag v2.4.1), locked 2026-12-23`.
/// @throws std::bad_alloc If memory runs out.
std::string release_text(const core::CustomRelease &release)
{
    std::string text = release.version;
    if (!release.tag.empty())
        text += " (tag " + release.tag + ")";
    else if (!release.commit.empty())
        text += " (commit " + release.commit.substr(0, 12) + ")";
    if (!release.resolved_at.empty())
        text += ", locked " + release.resolved_at.substr(0, 10);
    return text;
}

/// @brief Collects the information of one recipe.
/// @param recipe Recipe.
/// @param lock The file's lock.
/// @return The information.
/// @throws std::bad_alloc If memory runs out.
CustomPackageInfo recipe_info(const core::CustomRecipe &recipe, const core::CustomLock &lock)
{
    CustomPackageInfo info;
    info.build = recipe.build
                     ? "build = \"" +
                           std::string(core::custom_build_system_name(recipe.build->system)) + "\""
                     : std::string("commands");
    if (!recipe.source)
    {
        info.source = "none";
        return info;
    }
    info.source = source_text(*recipe.source);
    const auto locked = lock.find(recipe.id);
    if (locked == lock.end() ||
        locked->second.source_key != core::custom_source_key(*recipe.source, recipe.version))
    {
        info.needs_update = true;
        return info;
    }
    info.release = release_text(locked->second);
    info.declared = locked->second.dependencies;
    return info;
}
} // namespace

CustomPackageInfoSet load_custom_package_info(const std::filesystem::path &custom_file)
{
    CustomPackageInfoSet set;
    std::error_code error;
    if (custom_file.empty() || !std::filesystem::exists(custom_file, error))
        return set;
    try
    {
        const std::vector<core::CustomRecipe> recipes = core::read_custom_recipes(custom_file);
        const core::CustomLock lock = core::read_custom_lock(core::custom_lock_path(custom_file));
        for (const core::CustomRecipe &recipe : recipes)
            set.packages.emplace(recipe.id, recipe_info(recipe, lock));
    }
    catch (const std::exception &failure)
    {
        set.packages.clear();
        set.error = failure.what();
    }
    return set;
}

std::vector<std::string> custom_package_info_lines(const CustomPackageInfo &info)
{
    std::vector<std::string> lines = {"Upstream: " + info.source};
    if (info.needs_update)
        lines.emplace_back("Not locked for these source settings: run custom-update "
                           "(Commands tab) before plan");
    else if (!info.release.empty())
        lines.push_back("Locked: " + info.release);
    lines.push_back("Built with: " + info.build);
    if (!info.declared.empty())
    {
        std::string declared = "Declared dependencies:";
        for (const std::string &key : info.declared)
            declared += " " + key;
        lines.push_back(std::move(declared));
    }
    return lines;
}

bool command_changes_packages(std::string_view command)
{
    return command == "fetch" || command == "custom-add" || command == "custom-update";
}

} // namespace alfs::tui
