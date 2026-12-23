#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/SourceInspection.hpp"
#include "alfs/runner/UpstreamReleases.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "CustomPackageSupport.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief What one `custom-update` run works on.
struct CustomUpdateRun
{
    /// @brief Custom packages file.
    std::filesystem::path file;
    /// @brief Its lock file.
    std::filesystem::path lock_path;
    /// @brief Releases recorded so far.
    core::CustomLock lock;
    /// @brief Only report; download and write nothing.
    bool check = false;
    /// @brief Download locked releases again.
    bool refresh = false;
    /// @brief Directory that also receives the downloads, or empty.
    std::filesystem::path source_cache_dir;
    /// @brief Download settings.
    runner::SourceFetchOptions fetch;
    /// @brief Packages updated (or, with `check`, with a newer release).
    std::size_t changed = 0;
    /// @brief Packages whose lock entry is current.
    std::size_t current = 0;
    /// @brief Packages that failed.
    std::size_t failed = 0;
    /// @brief Messages for the summary event.
    std::vector<std::string> warnings;
};

/// @brief Picks the recipes the command works on.
/// @param recipes Recipes of the custom packages file.
/// @param requested IDs given on the command line; empty for every tracked recipe.
/// @param file Custom packages file, for messages.
/// @return The tracked recipes, in file order.
/// @throws std::runtime_error If a requested ID is not a tracked recipe of the file.
std::vector<core::CustomRecipe> tracked_recipes(const std::vector<core::CustomRecipe> &recipes,
                                                const std::vector<std::string> &requested,
                                                const std::filesystem::path &file)
{
    for (const std::string &id : requested)
    {
        const auto found = std::ranges::find(recipes, id, &core::CustomRecipe::id);
        if (found == recipes.end())
            throw std::runtime_error("'" + id + "' is not a package of " + file.string());
        if (!found->source)
            throw std::runtime_error("'" + id + "' has no [package.source] in " + file.string() +
                                     ", so it has no upstream releases to follow");
    }
    std::vector<core::CustomRecipe> tracked;
    for (const core::CustomRecipe &recipe : recipes)
    {
        if (recipe.source &&
            (requested.empty() || std::ranges::find(requested, recipe.id) != requested.end()))
            tracked.push_back(recipe);
    }
    return tracked;
}

/// @brief Records a warning: printed, kept for the summary, and sent as a message event.
/// @param run Command state.
/// @param warning Warning text.
/// @throws None.
void warn(CustomUpdateRun &run, const std::string &warning)
{
    std::cout << "[WARN] " << warning << "\n";
    run.warnings.push_back(warning);
    runner::EventStream::process().message("warning", warning);
}

/// @brief Warns when a new release lacks the files of the recipe's build template.
/// @param run Command state.
/// @param recipe Recipe with a build template.
/// @param version Version of the release.
/// @param inspection What the release archive told.
/// @throws None.
void check_build_files(CustomUpdateRun &run, const core::CustomRecipe &recipe,
                       const std::string &version, const runner::SourceInspection &inspection)
{
    if (!recipe.build)
        return;
    const core::CustomBuild &build = *recipe.build;
    if (core::has_build_files(build.system, inspection.top_files))
        return;
    const core::BuildSystemGuess &guess = inspection.build;
    warn(run, recipe.id + ": " + version + " has no files of build = \"" +
                  std::string(core::custom_build_system_name(build.system)) + "\"" +
                  (guess.system ? "; its files suggest build = \"" +
                                      std::string(core::custom_build_system_name(*guess.system)) +
                                      "\" (" + guess.evidence + ")"
                                : std::string()) +
                  ": check the recipe before building it");
}

/// @brief Warns about the dependencies a new release declares that the locked one did not.
/// @param run Command state.
/// @param recipe Tracked recipe.
/// @param version Version of the new release.
/// @param locked Lock entry before the update, or null.
/// @param dependencies Lock keys of the new release's declarations, sorted.
/// @throws None.
void check_new_dependencies(CustomUpdateRun &run, const core::CustomRecipe &recipe,
                            const std::string &version, const core::CustomRelease *locked,
                            const std::vector<std::string> &dependencies)
{
    // A lock entry without dependencies was written before they were read: nothing to compare.
    if (locked == nullptr || locked->dependencies.empty())
        return;
    std::vector<std::string> added;
    std::ranges::set_difference(dependencies, locked->dependencies, std::back_inserter(added));
    if (added.empty())
        return;
    std::string list;
    for (const std::string &key : added)
        list += (list.empty() ? "" : ", ") + key;
    warn(run, recipe.id + ": " + version + " declares new dependencies (" + list +
                  "): check the recipe's required and optional lists");
}

/// @brief Reports the comparison of an upstream release with the lock (`--check`).
/// @param run Command state.
/// @param recipe Tracked recipe.
/// @param choice Newest fitting upstream release.
/// @param locked Lock entry, or null.
/// @param current Whether the lock entry already records this release.
/// @throws None.
void report_check(CustomUpdateRun &run, const core::CustomRecipe &recipe,
                  const runner::UpstreamChoice &choice, const core::CustomRelease *locked,
                  bool current)
{
    runner::EventStream &events = runner::EventStream::process();
    const std::string &version = choice.candidate.version;
    std::string detail;
    if (current)
    {
        ++run.current;
        detail = "up to date (" + version + ")";
    }
    else
    {
        ++run.changed;
        detail = locked == nullptr ? "not locked yet; newest " + version
                 : locked->version == version
                     ? "source settings changed; " + version + " to be locked again"
                     : locked->version + " -> " + version + " available";
    }
    std::cout << "[CHECK] " << recipe.id << ": " << detail << "\n";
    events.step("custom/" + recipe.id, recipe.id, "ok", detail);
}

/// @brief Downloads a new release of a recipe and records it in the lock file.
/// @param run Command state; its lock is updated and written.
/// @param recipe Tracked recipe.
/// @param choice Newest fitting upstream release.
/// @param locked Lock entry before the update, or null.
/// @throws std::runtime_error If the download fails or the lock cannot be written.
void update_release(CustomUpdateRun &run, const core::CustomRecipe &recipe,
                    const runner::UpstreamChoice &choice, const core::CustomRelease *locked)
{
    const std::string &version = choice.candidate.version;
    std::cout << "[CUSTOM] " << recipe.id << ": "
              << (locked == nullptr ? std::string("new, ") : locked->version + " -> ") << version
              << (choice.candidate.tag.empty() ? std::string()
                                               : " (tag " + choice.candidate.tag + ")")
              << "\n";
    // An archive is read for the files of the build template and the declared dependencies;
    // one that cannot be read is still locked, with a warning.
    std::optional<runner::SourceInspection> inspection;
    std::string inspection_error;
    const bool cargo = recipe.build && recipe.build->system == core::CustomBuildSystem::Cargo;
    std::vector<core::VendoredCrate> crates;
    const runner::ReleaseInspector inspect = [&](const std::filesystem::path &file)
    {
        // A Cargo release must give its crates, or its offline build cannot run: that ends
        // the download as a failure. Other releases are locked even when they cannot be read.
        if (cargo)
        {
            inspection = runner::inspect_source_archive(file);
            crates = cargo_release_crates(*inspection, recipe.id, version);
            return;
        }
        if (!runner::is_archive_filename(file.filename().string()))
            return;
        try
        {
            inspection = runner::inspect_source_archive(file);
        }
        catch (const std::runtime_error &error)
        {
            inspection_error = error.what();
        }
    };
    core::CustomRelease release = runner::download_custom_release(
        recipe, choice, run.fetch, custom_fetch_hooks(), run.source_cache_dir, inspect);
    release.crates = std::move(crates);
    if (!inspection_error.empty())
        warn(run, recipe.id + ": " + version + " could not be read for its build files (" +
                      inspection_error + ")");
    if (locked != nullptr && locked->url == release.url && locked->sha256 != release.sha256)
        warn(run, recipe.id + ": the file of " + version + " changed upstream (SHA-256 " +
                      locked->sha256.substr(0, kShortDigest) + " -> " +
                      release.sha256.substr(0, kShortDigest) + ")");
    if (inspection)
    {
        check_build_files(run, recipe, version, *inspection);
        release.dependencies = declared_dependency_keys(inspection->dependencies);
        check_new_dependencies(run, recipe, version, locked, release.dependencies);
    }
    const std::string detail = locked_release_detail(release);
    run.lock[recipe.id] = std::move(release);
    core::write_custom_lock(run.lock_path, run.lock, run.file.filename().string());
    ++run.changed;
    std::cout << "[CUSTOM] " << recipe.id << ": locked " << detail << "\n";
    runner::EventStream::process().step("custom/" + recipe.id, recipe.id, "ok", detail);
}

/// @brief Looks up, and unless checking, locks the newest release of one recipe.
/// @param run Command state.
/// @param recipe Tracked recipe.
/// @throws std::runtime_error If the upstream cannot be read, no release fits, or the
///         download fails.
void process_recipe(CustomUpdateRun &run, const core::CustomRecipe &recipe)
{
    runner::EventStream::process().step(
        "custom/" + recipe.id, recipe.id, "running",
        "reading the " +
            std::string(core::custom_source_type_name(core::tracked_source(recipe).type)) +
            " source");
    const std::vector<runner::UpstreamCandidate> candidates =
        runner::list_upstream_candidates(recipe, {});
    const runner::UpstreamChoice choice = runner::select_upstream_release(recipe, candidates);
    const auto entry = run.lock.find(recipe.id);
    const core::CustomRelease *locked = entry == run.lock.end() ? nullptr : &entry->second;
    const bool current = locked != nullptr &&
                         locked->source_key == core::custom_source_key(core::tracked_source(recipe),
                                                                       recipe.version) &&
                         locked->version == choice.candidate.version &&
                         locked->url == choice.file.url;
    if (run.check)
    {
        report_check(run, recipe, choice, locked, current);
        return;
    }
    if (current && !run.refresh)
    {
        ++run.current;
        const std::string detail = "up to date (" + locked->version + ")";
        std::cout << "[CUSTOM] " << recipe.id << ": " << detail << "\n";
        runner::EventStream::process().step("custom/" + recipe.id, recipe.id, "ok", detail);
        return;
    }
    update_release(run, recipe, choice, locked);
}

/// @brief Drops lock entries of packages the file no longer tracks.
/// @param run Command state; the lock is written when an entry goes.
/// @param recipes Every recipe of the file.
/// @throws std::runtime_error If the lock cannot be written.
void prune_lock(CustomUpdateRun &run, const std::vector<core::CustomRecipe> &recipes)
{
    std::vector<std::string> stale;
    for (const auto &[id, release] : run.lock)
    {
        const auto recipe = std::ranges::find(recipes, id, &core::CustomRecipe::id);
        if (recipe == recipes.end() || !recipe->source)
            stale.push_back(id);
    }
    for (const std::string &id : stale)
    {
        run.lock.erase(id);
        std::cout << "[CUSTOM] " << id << ": no longer tracked; dropped from the lock\n";
    }
    if (!stale.empty())
        core::write_custom_lock(run.lock_path, run.lock, run.file.filename().string());
}

/// @brief Writes the `summary` event of the run.
/// @param run Command state.
/// @param tracked Number of tracked packages worked on.
/// @throws None.
void write_summary(const CustomUpdateRun &run, std::size_t tracked)
{
    const std::vector<std::pair<std::string, std::string>> items = {
        {"Custom packages", run.file.string()},
        {"Lock", run.lock_path.string()},
        {"Tracked packages", std::to_string(tracked)},
        {run.check ? "Newer releases" : "Updated", std::to_string(run.changed)},
        {"Up to date", std::to_string(run.current)},
        {"Failed", std::to_string(run.failed)}};
    runner::EventStream::process().summary(run.check ? "Custom package release check"
                                                     : "Custom package releases",
                                           items, run.warnings);
}

/// @brief Prepares a run from the options and the configuration.
/// @param options Parsed options (see `core::custom_update_command_spec`).
/// @param config Loaded configuration.
/// @return The run state with the lock read; nothing downloaded yet.
/// @throws std::runtime_error If no custom packages file is named or the lock is invalid.
CustomUpdateRun prepare_run(const core::OptionValues &options, const core::DistroConfig &config)
{
    CustomUpdateRun run;
    run.file = custom_packages_file(options, config);
    run.lock_path = core::custom_lock_path(run.file);
    run.lock = core::read_custom_lock(run.lock_path);
    run.check = options.flag("check");
    run.refresh = options.flag("refresh");
    run.source_cache_dir = custom_source_cache(options, config);
    run.fetch = custom_fetch_options(config);
    return run;
}

/// @brief Works through the tracked recipes; a failing one does not stop the others.
/// @param run Command state; counts and the lock are updated.
/// @param tracked Tracked recipes to work on.
/// @throws std::runtime_error If the lock cannot be written.
void process_recipes(CustomUpdateRun &run, const std::vector<core::CustomRecipe> &tracked)
{
    for (const core::CustomRecipe &recipe : tracked)
    {
        if (runner::build_stop_requested())
        {
            std::cout << "[STOP] Stopped before " << recipe.id << "\n";
            ++run.failed;
            break;
        }
        try
        {
            process_recipe(run, recipe);
        }
        catch (const std::exception &error)
        {
            ++run.failed;
            std::cout << "[FAIL] " << recipe.id << ": " << error.what() << "\n";
            run.warnings.push_back(recipe.id + ": " + error.what());
            runner::EventStream::process().step("custom/" + recipe.id, recipe.id, "failed",
                                                error.what());
        }
    }
}

/// @brief Looks up the newest upstream releases of tracked custom packages.
///
/// @details Each tracked recipe of the custom packages file is a `step` event
/// (`custom/<id>`), and a `summary` event ends the run. A failing package does not
/// stop the others.
///
/// @param options Parsed options (see `core::custom_update_command_spec`).
/// @return Exit code 0, or 1 when a package failed or the run was stopped.
/// @throws std::runtime_error If the configuration, the custom packages file, or its lock
///         cannot be read, or a requested ID is not a tracked package.
int run_custom_update(const core::OptionValues &options)
{
    const core::DistroConfig config = load_config_option(options);
    CustomUpdateRun run = prepare_run(options, config);
    const std::vector<core::CustomRecipe> recipes = core::read_custom_recipes(run.file);
    const std::vector<std::string> requested = options.list("packages");
    const std::vector<core::CustomRecipe> tracked = tracked_recipes(recipes, requested, run.file);
    // Ctrl+C ends a running download and removes its partial file.
    runner::install_build_signal_handlers();
    if (tracked.empty())
        std::cout << "[CUSTOM] " << run.file.string()
                  << " has no tracked packages (entries with [package.source])\n";
    process_recipes(run, tracked);
    if (!run.check && requested.empty() && !runner::build_stop_requested())
        prune_lock(run, recipes);
    std::cout << "[CUSTOM] " << tracked.size() << " tracked, " << run.changed
              << (run.check ? " with a newer release, " : " updated, ") << run.current
              << " up to date, " << run.failed << " failed"
              << (run.check ? std::string() : "; lock: " + run.lock_path.string()) << "\n";
    write_summary(run, tracked.size());
    return run.failed > 0 ? 1 : 0;
}
} // namespace

Command register_custom_update_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::custom_update_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_custom_update(*options); }};
}

} // namespace alfs::cli
