#include "alfs/core/CustomRecipe.hpp"

#include "alfs/core/CustomSource.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Keys a `[package.source]` table may hold.
constexpr std::array<std::string_view, 11> kSourceKeys = {
    "type",        "url",          "repo",    "project", "path",      "branch",
    "tag_pattern", "file_pattern", "archive", "series",  "prerelease"};

/// @brief Reads the strings of a TOML array; other elements are skipped.
/// @param tbl Table holding the array.
/// @param key Name of the array.
/// @return The strings in order; empty when the key is missing or not an array.
/// @throws std::bad_alloc If the list cannot grow.
std::vector<std::string> read_string_array(const toml::table &tbl, std::string_view key)
{
    std::vector<std::string> out;
    if (const toml::array *arr = tbl[key].as_array())
    {
        for (const toml::node &elem : *arr)
        {
            if (const auto text = elem.value<std::string>())
                out.push_back(*text);
        }
    }
    return out;
}

/// @brief Reads the `artifacts` tables of a recipe; other elements are skipped.
/// @param tbl The package's `[[package]]` table.
/// @return The artifacts in order.
/// @throws std::bad_alloc If the artifact list cannot grow.
std::vector<SourceArtifact> read_artifacts(const toml::table &tbl)
{
    std::vector<SourceArtifact> artifacts;
    if (const toml::array *arts = tbl["artifacts"].as_array())
    {
        for (const toml::node &art_node : *arts)
        {
            const toml::table *art_tbl = art_node.as_table();
            if (!art_tbl)
                continue;
            SourceArtifact art;
            art.url = (*art_tbl)["url"].value_or(std::string{});
            art.filename = (*art_tbl)["filename"].value_or(std::string{});
            art.hash_algo = (*art_tbl)["hash_algo"].value_or(std::string{});
            art.checksum = (*art_tbl)["checksum"].value_or(std::string{});
            art.is_patch = (*art_tbl)["is_patch"].value_or(false);
            artifacts.push_back(std::move(art));
        }
    }
    return artifacts;
}

/// @brief Reads one text setting of a source table.
/// @param table The `[package.source]` table.
/// @param key Setting name.
/// @param label Recipe label for messages.
/// @return The text; empty when the key is missing.
/// @throws std::runtime_error If the value is not a string.
std::string read_source_text(const toml::table &table, std::string_view key,
                             const std::string &label)
{
    const toml::node *node = table.get(key);
    if (node == nullptr)
        return {};
    const std::optional<std::string> text = node->value<std::string>();
    if (!text)
        throw std::runtime_error(label + ": [package.source] '" + std::string(key) +
                                 "' must be a string");
    return *text;
}

/// @brief Reads the type of a source table.
/// @param table The `[package.source]` table.
/// @param label Recipe label for messages.
/// @return The source type.
/// @throws std::runtime_error If the type is missing or unknown.
CustomSourceType read_source_type(const toml::table &table, const std::string &label)
{
    const std::string type = read_source_text(table, "type", label);
    for (const CustomSourceType candidate : {CustomSourceType::Git, CustomSourceType::GitHub,
                                             CustomSourceType::Html, CustomSourceType::SourceForge})
    {
        if (type == custom_source_type_name(candidate))
            return candidate;
    }
    throw std::runtime_error(label +
                             ": [package.source] 'type' must be 'git', 'github', 'html', "
                             "or 'sourceforge'" +
                             (type.empty() ? std::string() : ", not '" + type + "'"));
}

/// @brief Reads and checks the `[package.source]` table of a recipe.
/// @param node The table's node.
/// @param recipe Recipe being read (ID and pinned version).
/// @param label Recipe label for messages.
/// @return The source settings.
/// @throws std::runtime_error If the table has an unknown key, a value of the wrong kind,
///         or settings that cannot be used together.
CustomSource read_source(const toml::node &node, const CustomRecipe &recipe,
                         const std::string &label)
{
    const toml::table *table = node.as_table();
    if (table == nullptr)
        throw std::runtime_error(label + ": 'source' must be a table ([package.source])");
    for (const auto &[key, value] : *table)
    {
        if (std::ranges::find(kSourceKeys, key.str()) == kSourceKeys.end())
            throw std::runtime_error(label + ": unknown [package.source] key '" +
                                     std::string(key.str()) + "'");
    }
    CustomSource source;
    source.type = read_source_type(*table, label);
    source.url = read_source_text(*table, "url", label);
    source.repo = read_source_text(*table, "repo", label);
    source.project = read_source_text(*table, "project", label);
    source.path = read_source_text(*table, "path", label);
    source.branch = read_source_text(*table, "branch", label);
    source.tag_pattern = read_source_text(*table, "tag_pattern", label);
    source.file_pattern = read_source_text(*table, "file_pattern", label);
    source.archive = read_source_text(*table, "archive", label);
    source.series = read_source_text(*table, "series", label);
    if (const toml::node *prerelease = table->get("prerelease"))
    {
        const std::optional<bool> flag = prerelease->value<bool>();
        if (!flag)
            throw std::runtime_error(label + ": [package.source] 'prerelease' must be true or "
                                             "false");
        source.prerelease = *flag;
    }
    const std::vector<std::string> problems = custom_source_problems(source, recipe.version);
    if (!problems.empty())
        throw std::runtime_error(label + ": " + problems.front());
    return source;
}

/// @brief Reads the execution context of a recipe.
/// @param tbl The package's table.
/// @param id Package ID for messages.
/// @return The context; `chroot_root` when the entry has none.
/// @throws std::runtime_error If the context is unknown.
ExecContext read_context(const toml::table &tbl, const std::string &id)
{
    const std::string context = tbl["context"].value_or(std::string("chroot_root"));
    if (context == "chroot_root")
        return ExecContext::ChrootRoot;
    if (context == "chroot_unprivileged")
        return ExecContext::ChrootUnprivileged;
    if (context == "host_cross_user")
        return ExecContext::HostCrossUser;
    throw std::runtime_error("Invalid context '" + context + "' for custom package '" + id + "'");
}

/// @brief Reads one `[[package]]` entry.
/// @param item The entry.
/// @param path Custom packages file, for messages.
/// @return The recipe.
/// @throws std::runtime_error If the entry is not a table, lacks its ID or commands, names an
///         unknown context, or has an invalid source table.
CustomRecipe read_recipe(const toml::node &item, const std::filesystem::path &path)
{
    const toml::table *tbl = item.as_table();
    if (!tbl)
        throw std::runtime_error("Invalid [[package]] entry in " + path.string());
    const auto id = (*tbl)["id"].value<std::string>();
    if (!id || id->empty())
        throw std::runtime_error("Custom [[package]] entry missing required 'id' in " +
                                 path.string());
    CustomRecipe recipe;
    recipe.id = *id;
    recipe.commands = read_string_array(*tbl, "commands");
    if (recipe.commands.empty())
        throw std::runtime_error("Custom package '" + *id +
                                 "' missing required non-empty 'commands' array");
    recipe.name = (*tbl)["name"].value_or(*id);
    recipe.version = (*tbl)["version"].value_or(std::string{});
    recipe.context = read_context(*tbl, *id);
    recipe.menu_path = read_string_array(*tbl, "menu_path");
    if (recipe.menu_path.empty())
        recipe.menu_path = {"Custom"};
    recipe.required = read_string_array(*tbl, "required");
    recipe.recommended = read_string_array(*tbl, "recommended");
    recipe.optional = read_string_array(*tbl, "optional");
    recipe.runtime = read_string_array(*tbl, "runtime");
    recipe.estimated_sbu = (*tbl)["estimated_sbu"].value_or(0.0);
    recipe.estimated_disk_mb = (*tbl)["estimated_disk_mb"].value_or(0.0);
    recipe.artifacts = read_artifacts(*tbl);
    if (const toml::node *source = tbl->get("source"))
        recipe.source =
            read_source(*source, recipe, "Custom package '" + recipe.id + "' in " + path.string());
    return recipe;
}
} // namespace

std::vector<CustomRecipe> read_custom_recipes(const std::filesystem::path &path)
{
    std::vector<CustomRecipe> recipes;
    if (path.empty())
        return recipes;
    if (!std::filesystem::exists(path))
        throw std::runtime_error("Custom packages file not found: " + path.string());
    toml::table root;
    try
    {
        root = toml::parse_file(path.string());
    }
    catch (const toml::parse_error &err)
    {
        throw std::runtime_error("Failed to parse custom packages TOML '" + path.string() +
                                 "': " + std::string(err.description()));
    }
    const toml::array *packages = root["package"].as_array();
    if (!packages)
        return recipes;
    for (const toml::node &item : *packages)
    {
        CustomRecipe recipe = read_recipe(item, path);
        const bool repeated = std::ranges::any_of(recipes, [&](const CustomRecipe &known)
                                                  { return known.id == recipe.id; });
        if (repeated && recipe.source)
            throw std::runtime_error("Custom package '" + recipe.id + "' appears twice in " +
                                     path.string());
        recipes.push_back(std::move(recipe));
    }
    return recipes;
}

std::filesystem::path custom_lock_path(const std::filesystem::path &custom_file)
{
    std::filesystem::path lock = custom_file;
    lock.replace_extension(".lock");
    return lock;
}

const CustomSource &tracked_source(const CustomRecipe &recipe)
{
    if (!recipe.source)
        throw std::invalid_argument("Custom package '" + recipe.id +
                                    "' has no [package.source] table");
    return *recipe.source;
}

std::vector<std::string> custom_package_names(const CustomRecipe &recipe)
{
    std::vector<std::string> names = {recipe.id};
    const auto add = [&names](std::string name)
    {
        if (!name.empty() && std::ranges::find(names, name) == names.end())
            names.push_back(std::move(name));
    };
    add(recipe.name);
    if (recipe.source)
    {
        add(repository_name(recipe.source->repo));
        add(repository_name(recipe.source->url));
        add(recipe.source->project);
    }
    return names;
}

} // namespace alfs::core
