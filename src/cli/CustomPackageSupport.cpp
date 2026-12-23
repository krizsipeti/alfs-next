#include "CustomPackageSupport.hpp"

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/DependencyMatch.hpp"
#include "alfs/core/DependencyScan.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/SourceFetch.hpp"
#include "alfs/runner/SourceInspection.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "CommandSupport.hpp"

namespace alfs::cli
{

std::filesystem::path custom_packages_file(const core::OptionValues &options,
                                           const core::DistroConfig &config)
{
    std::filesystem::path file = options.text("file").empty()
                                     ? std::filesystem::path(config.custom_file)
                                     : std::filesystem::path(options.text("file"));
    if (file.empty())
        throw std::runtime_error("No custom packages file: set [books].custom_file in the "
                                 "configuration or pass --file");
    return file;
}

std::filesystem::path custom_source_cache(const core::OptionValues &options,
                                          const core::DistroConfig &config)
{
    return options.given("source-cache-dir")
               ? std::filesystem::path(options.text("source-cache-dir"))
               : std::filesystem::path(config.source_cache_dir);
}

runner::SourceFetchOptions custom_fetch_options(const core::DistroConfig &config)
{
    runner::SourceFetchOptions fetch;
    fetch.mirrors = config.mirrors;
    fetch.retries = config.download_retries;
    fetch.connect_timeout = config.download_timeout;
    fetch.should_stop = []
    {
        return runner::build_stop_requested();
    };
    return fetch;
}

runner::SourceFetchHooks custom_fetch_hooks()
{
    runner::SourceFetchHooks hooks;
    hooks.attempt_started = [](const std::string &url)
    {
        std::cout << "[CUSTOM]   downloading " << url << "\n" << std::flush;
    };
    hooks.log = [](const std::string &line)
    {
        std::cout << line << "\n" << std::flush;
    };
    return hooks;
}

std::string locked_release_detail(const core::CustomRelease &release)
{
    const std::string checked =
        release.upstream_checksum.empty()
            ? std::string(" (computed here)")
            : " (upstream " +
                  release.upstream_checksum.substr(0, release.upstream_checksum.find(':')) +
                  " checked)";
    return release.version + ", SHA-256 " + release.sha256.substr(0, kShortDigest) + checked;
}

namespace
{
/// @brief Returns the node a custom recipe gives the dependency matching.
/// @param recipe Recipe.
/// @return A buildable `custom:<id>` node with the recipe's name and ID; no steps.
/// @throws std::bad_alloc If memory runs out.
core::PackageNode recipe_node(const core::CustomRecipe &recipe)
{
    core::PackageNode node;
    node.node_id = "custom:" + recipe.id;
    node.xml_id = recipe.id;
    node.name = recipe.name.empty() ? recipe.id : recipe.name;
    node.book = core::BookSource::Custom;
    node.buildable = true;
    return node;
}
} // namespace

DependencyContext load_dependency_context(const core::DistroConfig &config,
                                          const std::vector<core::CustomRecipe> &recipes)
{
    DependencyContext context;
    // The file custom-add creates is not there yet; its recipes come from @p recipes anyway.
    core::DistroConfig books = config;
    std::error_code missing;
    if (!books.custom_file.empty() && !std::filesystem::exists(books.custom_file, missing))
        books.custom_file.clear();
    try
    {
        std::vector<std::string> ignored_warnings;
        context.packages = load_configured_packages(
            books, load_placeholder_rules(core::locate_rules_file(kDefaultRulesPath)),
            &ignored_warnings, CustomLocks::Optional);
        const bool has_base = std::ranges::any_of(
            context.packages, [](const core::PackageNode &node)
            { return node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS; });
        if (!has_base)
            context.notes.emplace_back("the base book is not checked out (run alfs-builder "
                                       "fetch): dependencies of the base system are not known");
    }
    catch (const std::exception &error)
    {
        context.packages.clear();
        context.notes.push_back(std::string("the books could not be loaded (") + error.what() +
                                "): dependencies are matched against the custom packages only");
    }
    for (const core::CustomRecipe &recipe : recipes)
    {
        core::PackageNode node = recipe_node(recipe);
        if (std::ranges::find(context.packages, node.node_id, &core::PackageNode::node_id) ==
            context.packages.end())
            context.packages.push_back(std::move(node));
    }
    try
    {
        context.rules = core::DependencyNameRules::load(
            core::require_rules_file(std::string(kDependencyNamesPath)));
    }
    catch (const std::exception &error)
    {
        context.notes.push_back(std::string("no dependency name rules (") + error.what() + ")");
    }
    return context;
}

std::string dependency_match_text(const core::DependencyMatch &match)
{
    const core::DeclaredDependency &declared = match.declared;
    std::string text = declared.name;
    if (!declared.version.empty())
        text += " " + declared.version;
    text += " (" + std::string(core::dependency_kind_name(declared.kind)) + ", " + declared.file +
            (declared.required ? ")" : ", optional)");
    text += ": ";
    text += match.base_system       ? std::string("base system")
            : match.node_id.empty() ? std::string("not found")
                                    : match.node_id;
    return text;
}

std::vector<std::string>
declared_dependency_keys(const std::vector<core::DeclaredDependency> &declared)
{
    std::vector<std::string> keys;
    keys.reserve(declared.size());
    for (const core::DeclaredDependency &dependency : declared)
        keys.push_back(core::declared_dependency_key(dependency));
    std::ranges::sort(keys);
    const auto [first, last] = std::ranges::unique(keys);
    keys.erase(first, last);
    return keys;
}

const std::vector<core::VendoredCrate> &
cargo_release_crates(const runner::SourceInspection &inspection, const std::string &id,
                     const std::string &version)
{
    if (!inspection.crates)
        throw std::runtime_error("Cannot vendor the crates of " + id + " " + version + ": " +
                                 inspection.crates_error +
                                 "; the offline build would need the network");
    return *inspection.crates;
}

} // namespace alfs::cli
