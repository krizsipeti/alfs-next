#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/CargoVendor.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookLoader.hpp"

#include <filesystem>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace alfs::parser
{

namespace
{
/// @brief Tells why the lock has no usable release for a tracked recipe.
/// @param recipe Recipe with a source table.
/// @param lock Releases of the lock file.
/// @param lock_path Lock file, for messages.
/// @return The reason, naming the `custom-update` run that fixes it, or empty when the lock
///         has a release resolved for the recipe's current source settings.
/// @throws std::bad_alloc If memory runs out.
std::string locked_release_problem(const core::CustomRecipe &recipe, const core::CustomLock &lock,
                                   const std::filesystem::path &lock_path)
{
    const auto entry = lock.find(recipe.id);
    if (entry == lock.end())
        return "Custom package '" + recipe.id + "' follows an upstream " +
               std::string(core::custom_source_type_name(core::tracked_source(recipe).type)) +
               " source, but " + lock_path.string() +
               " has no release for it; run `alfs-builder custom-update " + recipe.id + "`";
    if (entry->second.source_key !=
        core::custom_source_key(core::tracked_source(recipe), recipe.version))
        return "The [package.source] of custom package '" + recipe.id + "' changed since " +
               lock_path.string() + " was written; run `alfs-builder custom-update " + recipe.id +
               "`";
    return {};
}

/// @brief Reads the lock of a custom packages file.
/// @param lock_path Lock file.
/// @param unlocked Receives the error instead of an exception when not null.
/// @return The releases; empty when the file is missing or, with @p unlocked, unreadable.
/// @throws std::runtime_error If the lock is invalid and @p unlocked is null.
core::CustomLock read_lock(const std::filesystem::path &lock_path,
                           std::vector<std::string> *unlocked)
{
    if (unlocked == nullptr)
        return core::read_custom_lock(lock_path);
    try
    {
        return core::read_custom_lock(lock_path);
    }
    catch (const std::runtime_error &error)
    {
        unlocked->emplace_back(error.what());
        return {};
    }
}

/// @brief Turns a custom package recipe into its plan node.
/// @param recipe Recipe from the custom packages file.
/// @return The `custom:<id>` node with one build step running the recipe's commands, or
///         the steps of its build template (core::custom_build_steps()).
/// @throws std::bad_alloc If memory runs out.
core::PackageNode make_custom_node(const core::CustomRecipe &recipe)
{
    core::PackageNode node;
    node.xml_id = recipe.id;
    node.node_id = "custom:" + recipe.id;
    node.book = core::BookSource::Custom;
    node.buildable = true;
    node.auto_schedule = false;
    node.name = recipe.name;
    node.version = recipe.version;
    node.context = recipe.context;
    node.menu_path = recipe.menu_path;
    node.dependencies.required = recipe.required;
    node.dependencies.recommended = recipe.recommended;
    node.dependencies.optional = recipe.optional;
    node.dependencies.runtime_required = recipe.runtime;
    node.estimated_sbu = recipe.estimated_sbu;
    node.estimated_disk_mb = recipe.estimated_disk_mb;
    node.artifacts = recipe.artifacts;

    if (recipe.build)
    {
        node.steps = core::custom_build_steps(*recipe.build);
        return node;
    }
    core::BuildStep step;
    step.role = core::CommandRole::Build;
    step.commands = recipe.commands;
    node.steps.push_back(std::move(step));
    return node;
}
/// @brief Gives a tracked recipe's node its locked release.
///
/// @details The release file becomes the first artifact. A `build = "cargo"` recipe also
/// gets its locked crates as artifacts after it and, first of its steps, the step that
/// vendors them (core::cargo_vendor_step()), so `cargo` finds them without the network.
///
/// @param node The recipe's node; changed in place.
/// @param recipe The recipe.
/// @param release Its locked release.
/// @throws std::bad_alloc If memory runs out.
void apply_locked_release(core::PackageNode &node, const core::CustomRecipe &recipe,
                          const core::CustomRelease &release)
{
    node.version = release.version;
    node.artifacts.insert(node.artifacts.begin(), core::custom_release_artifact(release));
    if (!recipe.build || recipe.build->system != core::CustomBuildSystem::Cargo ||
        release.crates.empty())
        return;
    auto position = node.artifacts.begin() + 1;
    for (const core::VendoredCrate &crate : release.crates)
        position = std::next(node.artifacts.insert(position, core::crate_artifact(crate)));
    node.steps.insert(node.steps.begin(), core::cargo_vendor_step(release.crates));
}
} // namespace

std::vector<core::PackageNode>
BookLoader::load_custom_packages(const std::filesystem::path &toml_path,
                                 std::vector<std::string> *unlocked)
{
    std::vector<core::PackageNode> nodes;
    const std::vector<core::CustomRecipe> recipes = core::read_custom_recipes(toml_path);
    std::optional<core::CustomLock> lock;
    const std::filesystem::path lock_path = core::custom_lock_path(toml_path);
    for (const core::CustomRecipe &recipe : recipes)
    {
        core::PackageNode node = make_custom_node(recipe);
        if (recipe.source)
        {
            // Only a file with tracked packages needs its lock.
            if (!lock)
                lock = read_lock(lock_path, unlocked);
            const std::string problem = locked_release_problem(recipe, *lock, lock_path);
            if (problem.empty())
            {
                apply_locked_release(node, recipe, lock->at(recipe.id));
            }
            else if (unlocked != nullptr)
                unlocked->push_back(problem);
            else
                throw std::runtime_error(problem);
        }
        nodes.push_back(std::move(node));
    }
    return nodes;
}

} // namespace alfs::parser
