#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/DependencyMatch.hpp"
#include "alfs/core/DependencyScan.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/SourceInspection.hpp"
#include "alfs/runner/UpstreamReleases.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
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
/// @brief First lines of a custom packages file that `custom-add` creates.
constexpr std::string_view kNewFileHeader =
    "# Custom packages of alfs-next (docs/custom-packages.md).\n"
    "# custom-add appends recipes here; custom-update keeps their releases in the .lock\n"
    "# file beside this one.\n";

/// @brief Top-level file names listed when no build system fits.
constexpr std::size_t kListedTopFiles = 12;

/// @brief What one `custom-add` run works on.
struct CustomAddRun
{
    /// @brief Custom packages file as given (for messages).
    std::filesystem::path file;
    /// @brief The file written: @ref file, or the file its symbolic link points to.
    std::filesystem::path target;
    /// @brief Content of the file before the run; empty for a new file.
    std::string text;
    /// @brief Lock file of the custom packages file.
    std::filesystem::path lock_path;
    /// @brief Releases recorded in the lock before the run.
    core::CustomLock lock;
    /// @brief The address the package was added from.
    std::string url;
    /// @brief The recipe being added.
    core::CustomRecipe recipe;
    /// @brief Only show the recipe; write nothing.
    bool dry_run = false;
    /// @brief Download settings.
    runner::SourceFetchOptions fetch;
    /// @brief Directory that also receives the download, or empty.
    std::filesystem::path source_cache_dir;
    /// @brief Recipes of the custom packages file before the run.
    std::vector<core::CustomRecipe> recipes;
    /// @brief Notes for the user and the summary event.
    std::vector<std::string> warnings;
};

/// @brief Applies the source options of the command line to a guessed source.
/// @param source Source read from the address; changed in place.
/// @param options Parsed options (`--branch`, `--series`, `--prerelease`, `--tag-pattern`).
/// @throws std::runtime_error If `--branch` is given for a source that is not a repository.
void apply_source_options(core::CustomSource &source, const core::OptionValues &options)
{
    if (!options.text("branch").empty())
    {
        // GitHub's releases have no branches: its repository is followed as a Git source.
        if (source.type == core::CustomSourceType::GitHub)
        {
            source.type = core::CustomSourceType::Git;
            source.url = "https://github.com/" + source.repo + ".git";
            source.repo.clear();
        }
        if (source.type != core::CustomSourceType::Git)
            throw std::runtime_error("--branch needs a Git repository address, not a " +
                                     std::string(core::custom_source_type_name(source.type)) +
                                     " source");
        source.branch = options.text("branch");
    }
    source.series = options.text("series");
    source.tag_pattern = options.text("tag-pattern");
    source.prerelease = options.flag("prerelease");
}

/// @brief Reads the custom packages file and its lock before anything is downloaded.
/// @param run Command state; the file, its text, and the lock are filled in.
/// @param id ID of the package to add.
/// @throws std::runtime_error If the file or the lock is invalid, or the file already has
///         a package with the ID.
void read_existing_files(CustomAddRun &run, const std::string &id)
{
    std::error_code missing;
    // A link is resolved first, so its target gets the recipe and the link stays.
    run.target = std::filesystem::exists(run.file, missing) ? std::filesystem::canonical(run.file)
                                                            : run.file;
    if (const std::optional<std::string> text = core::read_regular_file(run.target))
    {
        run.text = *text;
        run.recipes = core::parse_custom_recipes(run.text, run.file);
        if (std::ranges::find(run.recipes, id, &core::CustomRecipe::id) != run.recipes.end())
            throw std::runtime_error(run.file.string() + " already has a package '" + id +
                                     "'; use custom-update to follow its releases, or pass "
                                     "--id to add it under another ID");
    }
    else if (std::filesystem::exists(run.target, missing))
        throw std::runtime_error(run.file.string() + " is not a regular file");
    run.lock_path = core::custom_lock_path(run.file);
    run.lock = core::read_custom_lock(run.lock_path);
}

/// @brief Prepares a run: the recipe from the address and options, and the files.
/// @param options Parsed options (see `core::custom_add_command_spec`).
/// @param config Loaded configuration.
/// @return The run state; nothing downloaded yet.
/// @throws std::runtime_error If the address, the ID, the source settings, or the files are
///         not usable.
CustomAddRun prepare_run(const core::OptionValues &options, const core::DistroConfig &config)
{
    CustomAddRun run;
    run.file = custom_packages_file(options, config);
    run.url = options.text("url");
    core::CustomSourceGuess guess = core::custom_source_from_url(run.url);
    apply_source_options(guess.source, options);
    core::CustomRecipe &recipe = run.recipe;
    recipe.id = options.text("id").empty() ? guess.id : options.text("id");
    if (recipe.id.empty())
        throw std::runtime_error("Cannot tell a package ID from " + run.url + "; pass --id");
    if (!core::is_valid_custom_package_id(recipe.id))
        throw std::runtime_error("'" + recipe.id +
                                 "' is not a valid package ID: use letters, digits, '.', '_', "
                                 "'+', and '-', starting with a letter or digit");
    recipe.name = options.text("name").empty() ? guess.name : options.text("name");
    if (recipe.name.empty())
        recipe.name = recipe.id;
    recipe.menu_path = {"Custom"};
    if (const std::vector<std::string> problems = core::custom_source_problems(guess.source, {});
        !problems.empty())
        throw std::runtime_error("The source of " + run.url +
                                 " cannot be followed: " + problems.front());
    recipe.source = std::move(guess.source);
    read_existing_files(run, recipe.id);
    run.dry_run = options.flag("dry-run");
    run.source_cache_dir =
        run.dry_run ? std::filesystem::path() : custom_source_cache(options, config);
    run.fetch = custom_fetch_options(config);
    return run;
}

/// @brief Records a note for the user: printed now, and kept for the summary event.
/// @param run Command state.
/// @param note Note text.
/// @throws None.
void add_note(CustomAddRun &run, const std::string &note)
{
    std::cout << "[NOTE] " << run.recipe.id << ": " << note << "\n";
    run.warnings.push_back(note);
}

/// @brief Lists the first top-level files of a release for a message.
/// @param files Top-level file names.
/// @return Up to kListedTopFiles names, separated by commas.
/// @throws std::bad_alloc If memory runs out.
std::string listed_files(const std::vector<std::string> &files)
{
    std::string text;
    for (std::size_t index = 0; index < files.size() && index < kListedTopFiles; ++index)
        text += (index == 0 ? "" : ", ") + files[index];
    if (files.size() > kListedTopFiles)
        text += ", ...";
    return text.empty() ? std::string("none") : text;
}

/// @brief Counts the matched dependencies for messages.
/// @param matches Matched declarations.
/// @return `5 dependencies: 2 required, 1 optional, 1 base system, 1 not found`, or
///         `no dependencies declared`.
/// @throws std::bad_alloc If memory runs out.
std::string dependency_summary(const std::vector<core::DependencyMatch> &matches)
{
    if (matches.empty())
        return "no dependencies declared";
    std::size_t required = 0;
    std::size_t optional = 0;
    std::size_t base = 0;
    std::size_t missing = 0;
    for (const core::DependencyMatch &match : matches)
    {
        if (match.base_system)
            ++base;
        else if (match.node_id.empty())
            ++missing;
        else if (match.declared.required)
            ++required;
        else
            ++optional;
    }
    return std::to_string(matches.size()) + " dependencies: " + std::to_string(required) +
           " required, " + std::to_string(optional) + " optional, " + std::to_string(base) +
           " base system, " + std::to_string(missing) + " not found";
}

/// @brief Decides the build template of the recipe.
/// @param run Command state; notes are added.
/// @param inspection What the release archive told.
/// @param requested Build system given with `--build`; empty to use the guess.
/// @param version Version of the release, for messages.
/// @return The build settings.
/// @throws std::runtime_error If no build system was given and none fits the release.
core::CustomBuild choose_build(CustomAddRun &run, const runner::SourceInspection &inspection,
                               const std::string &requested, const std::string &version)
{
    const core::BuildSystemGuess &guess = inspection.build;
    for (const std::string &note : guess.notes)
        add_note(run, note);
    std::optional<core::CustomBuildSystem> system = guess.system;
    if (!requested.empty())
    {
        system = core::parse_custom_build_system(requested);
        if (!system)
            throw std::runtime_error("Unknown build system '" + requested + "'; use " +
                                     core::custom_build_system_choices());
        if (guess.system && *guess.system != *system)
            add_note(run, "the release suggests build = \"" +
                              std::string(core::custom_build_system_name(*guess.system)) + "\" (" +
                              guess.evidence + "), but --build says \"" + requested + "\"");
    }
    if (!system)
        throw std::runtime_error("Cannot tell how to build " + run.recipe.id + " " + version +
                                 " (top-level files: " + listed_files(inspection.top_files) +
                                 "); pass --build with " + core::custom_build_system_choices() +
                                 ", or write the recipe's commands yourself");
    core::CustomBuild build;
    build.system = *system;
    if (guess.system && *guess.system == *system)
        build.configure_args = guess.configure_args;
    else if (*system == core::CustomBuildSystem::Make)
        build.configure_args = {"PREFIX=/usr"};
    return build;
}

/// @brief A downloaded release and what its archive told.
struct AddedRelease
{
    /// @brief The release to lock.
    core::CustomRelease release;
    /// @brief What the release archive told.
    runner::SourceInspection inspection;
    /// @brief The build template of the recipe.
    core::CustomBuild build;
    /// @brief Build system and where it came from, such as `meson (meson.build)`.
    std::string build_text;
    /// @brief The declared dependencies and the packages they were matched to.
    std::vector<core::DependencyMatch> dependencies;
};

/// @brief Makes the comment lines written above the new recipe.
/// @param run Command state.
/// @param added The downloaded release.
/// @return The comment lines, without `#`.
/// @throws std::bad_alloc If memory runs out.
std::vector<std::string> recipe_comments(const CustomAddRun &run, const AddedRelease &added)
{
    const core::CustomRelease &release = added.release;
    const core::BuildSystemGuess &guess = added.inspection.build;
    const bool guessed = guess.system && *guess.system == added.build.system;
    std::vector<std::string> comments = {
        "Added by alfs-builder custom-add on " + release.resolved_at.substr(0, 10) + " from " +
            run.url + " (" + release.version + ", " + release.filename + ").",
        "build = \"" + std::string(core::custom_build_system_name(added.build.system)) + "\": " +
            (guessed ? "found " + guess.evidence : std::string("given with --build")) + "."};
    const std::vector<std::string> &files = added.inspection.dependency_files;
    if (files.empty())
        comments.emplace_back("No meson.build, CMakeLists.txt, configure.ac, or pyproject.toml "
                              "declares dependencies: add them to required yourself.");
    else if (added.dependencies.empty())
        comments.push_back(listed_files(files) + " declare no dependencies.");
    else
        comments.push_back("Dependencies declared in " + listed_files(files) +
                           " (check them; a name that is not found may need a recipe or a "
                           "rule in rules/dependency_names.toml):");
    for (const core::DependencyMatch &match : added.dependencies)
        comments.push_back("  " + dependency_match_text(match));
    for (const std::string &note : run.warnings)
        comments.push_back("Note: " + note);
    return comments;
}

/// @brief Returns the new content of the custom packages file.
/// @param run Command state with the file's content.
/// @param entry The new recipe's text.
/// @return The old content (or the header of a new file) followed by the entry.
/// @throws std::runtime_error If the result does not read back with the new recipe.
std::string new_file_text(const CustomAddRun &run, const std::string &entry)
{
    std::string text = run.text.empty() ? std::string(kNewFileHeader) : run.text;
    if (!text.ends_with('\n'))
        text += '\n';
    text += entry;
    const std::vector<core::CustomRecipe> recipes = core::parse_custom_recipes(text, run.file);
    if (std::ranges::find(recipes, run.recipe.id, &core::CustomRecipe::id) == recipes.end())
        throw std::runtime_error("The new recipe of " + run.recipe.id +
                                 " does not read back from " + run.file.string());
    return text;
}

/// @brief Tells the user when `plan` would not read the file the recipe went into.
/// @param run Command state.
/// @param config Loaded configuration.
/// @throws None.
void hint_configured_file(const CustomAddRun &run, const core::DistroConfig &config)
{
    std::error_code error;
    const std::filesystem::path written = std::filesystem::absolute(run.file, error);
    const std::filesystem::path configured =
        config.custom_file.empty() ? std::filesystem::path()
                                   : std::filesystem::absolute(config.custom_file, error);
    if (!configured.empty() && core::normal_path(configured) == core::normal_path(written))
        return;
    std::cout << "[HINT] plan reads the recipes of [books].custom_file"
              << (config.custom_file.empty() ? std::string() : " (now " + config.custom_file + ")")
              << ": set it to \"" << run.file.string() << "\" in the configuration\n";
}

/// @brief Writes the `summary` event of the run.
/// @param run Command state.
/// @param release Release that was locked.
/// @param build_text Build system and where it came from.
/// @param dependencies Counts of the matched dependencies (dependency_summary()).
/// @throws None.
void write_summary(const CustomAddRun &run, const core::CustomRelease &release,
                   const std::string &build_text, const std::string &dependencies)
{
    std::vector<std::pair<std::string, std::string>> items = {
        {"Package", run.recipe.id},
        {"Version", release.version},
        {"Source",
         std::string(core::custom_source_type_name(core::tracked_source(run.recipe).type)) + " " +
             run.url},
        {"Build", build_text},
        {"Dependencies", dependencies},
        {"Custom packages", run.file.string()}};
    if (!run.dry_run)
        items.emplace_back("Lock", run.lock_path.string());
    runner::EventStream::process().summary(
        run.dry_run ? "Custom package preview" : "Custom package added", items, run.warnings);
}

/// @brief Tells whether a dependency list already names a package.
/// @param list Dependency references (`cmake`, `blfs:cmake`).
/// @param node_id Node ID of the package.
/// @return True when an entry names the node, with or without its book prefix.
/// @throws None.
bool names_package(const std::vector<std::string> &list, const std::string &node_id)
{
    const std::string_view bare = std::string_view(node_id).substr(node_id.find(':') + 1);
    return std::ranges::any_of(list, [&](const std::string &entry)
                               { return entry == node_id || entry == bare; });
}

/// @brief Maps the release's declared dependencies and adds them to the recipe.
///
/// @details A required declaration of a loaded package goes to `required`, one the build can
/// do without to `optional`; the base system needs none. Names that no package has are
/// collected in one note.
///
/// @param run Command state; the recipe's lists and the notes change.
/// @param added The downloaded release; its matches are filled in.
/// @param context Packages and rules to match against.
/// @throws std::bad_alloc If memory runs out.
void add_dependencies(CustomAddRun &run, AddedRelease &added, const DependencyContext &context)
{
    core::CustomRecipe &recipe = run.recipe;
    added.dependencies = core::match_declared_dependencies(
        added.inspection.dependencies, context.packages, context.rules, "custom:" + recipe.id);
    std::vector<std::string> missing;
    for (const core::DependencyMatch &match : added.dependencies)
    {
        if (match.node_id.empty())
        {
            if (!match.base_system && match.declared.required)
                missing.push_back(match.declared.name);
            continue;
        }
        if (names_package(recipe.required, match.node_id))
            continue;
        if (match.declared.required)
        {
            std::erase(recipe.optional, match.node_id);
            recipe.required.push_back(match.node_id);
        }
        else if (!names_package(recipe.optional, match.node_id))
            recipe.optional.push_back(match.node_id);
    }
    if (!missing.empty())
        add_note(run, "no loaded package provides the required " + listed_files(missing) +
                          ": add a recipe for it, or a rule to rules/dependency_names.toml");
}

/// @brief Finds, downloads, and inspects the newest release; decides the build template.
/// @param run Command state; the recipe gets its build template and dependencies.
/// @param requested Build system given with `--build`; empty to use the guess.
/// @param context Packages and rules the declared dependencies are matched against.
/// @return The release and what its archive told.
/// @throws std::runtime_error If no release fits, the download fails, or no build system
///         fits; nothing is then left in the source cache.
AddedRelease fetch_release(CustomAddRun &run, const std::string &requested,
                           const DependencyContext &context)
{
    core::CustomRecipe &recipe = run.recipe;
    const runner::UpstreamChoice choice =
        runner::select_upstream_release(recipe, runner::list_upstream_candidates(recipe, {}));
    std::cout << "[CUSTOM] " << recipe.id << ": newest release " << choice.candidate.version
              << (choice.candidate.tag.empty() ? std::string()
                                               : " (tag " + choice.candidate.tag + ")")
              << "\n";
    AddedRelease added;
    // The build system is decided before the release is copied into the source cache, so a
    // release that cannot be built leaves nothing behind.
    std::optional<core::CustomBuild> build;
    added.release = runner::download_custom_release(
        recipe, choice, run.fetch, custom_fetch_hooks(), run.source_cache_dir,
        [&](const std::filesystem::path &file)
        {
            added.inspection = runner::inspect_source_archive(file);
            build = choose_build(run, added.inspection, requested, choice.candidate.version);
            // A Cargo build without its crates cannot run offline: refuse it before the
            // release is copied anywhere.
            if (build->system == core::CustomBuildSystem::Cargo)
                static_cast<void>(
                    cargo_release_crates(added.inspection, recipe.id, choice.candidate.version));
        });
    std::cout << "[CUSTOM] " << recipe.id << ": " << locked_release_detail(added.release) << "\n";
    if (!build)
        throw std::logic_error("The release of " + recipe.id + " was not inspected");
    added.build = *build;
    recipe.build = added.build;
    const core::CustomBuildSystem system = added.build.system;
    if (const std::string_view tool = core::custom_build_tool(system); !tool.empty())
        recipe.required.emplace_back(tool);
    added.build_text =
        std::string(core::custom_build_system_name(system)) +
        (added.inspection.build.system == system ? " (" + added.inspection.build.evidence + ")"
                                                 : std::string(" (--build)"));
    std::cout << "[CUSTOM] " << recipe.id << ": build system " << added.build_text << "\n";
    if (system == core::CustomBuildSystem::Cargo)
    {
        added.release.crates =
            cargo_release_crates(added.inspection, recipe.id, added.release.version);
        std::cout << "[CUSTOM] " << recipe.id << ": " << added.release.crates.size()
                  << " crates from Cargo.lock, downloaded before the build\n";
    }
    add_dependencies(run, added, context);
    added.release.dependencies = declared_dependency_keys(added.inspection.dependencies);
    std::cout << "[CUSTOM] " << recipe.id << ": " << dependency_summary(added.dependencies) << "\n";
    return added;
}

/// @brief Writes the recipe and the lock, or with `--dry-run` only shows the recipe.
/// @param run Command state.
/// @param added The downloaded release.
/// @throws std::runtime_error If the new file does not read back or a file cannot be written.
void write_recipe(CustomAddRun &run, const AddedRelease &added)
{
    const std::string entry = core::format_custom_recipe(run.recipe, recipe_comments(run, added));
    const std::string text = new_file_text(run, entry);
    if (run.dry_run)
    {
        std::cout << "[DRY-RUN] Would add to " << run.file.string() << ":\n" << entry;
        return;
    }
    // The lock comes first: a recipe without its locked release would stop `plan`.
    run.lock[run.recipe.id] = added.release;
    core::write_custom_lock(run.lock_path, run.lock, run.file.filename().string());
    core::write_file_atomically(run.target, text);
    std::cout << "[CUSTOM] Added " << run.recipe.id << " to " << run.file.string() << " and locked "
              << added.release.version << " in " << run.lock_path.string() << ":\n"
              << entry;
}

/// @brief Adds a package that follows an upstream project to the custom packages file.
///
/// @details Reads the project's newest release, downloads and inspects it, writes the
/// recipe (with the detected build template) at the end of the custom packages file,
/// and locks the release. With `--dry-run` it only prints the recipe.
///
/// @param options Parsed options (see `core::custom_add_command_spec`).
/// @return Exit code 0.
/// @throws std::runtime_error If the address cannot be followed, no release fits, the
///         download fails, no build system fits, or a file cannot be written.
int run_custom_add(const core::OptionValues &options)
{
    const core::DistroConfig config = load_config_option(options);
    CustomAddRun run = prepare_run(options, config);
    const std::string &id = run.recipe.id;
    runner::EventStream &events = runner::EventStream::process();
    const std::string source_type(
        core::custom_source_type_name(core::tracked_source(run.recipe).type));
    std::cout << "[CUSTOM] " << id << ": " << source_type << " source " << run.url << "\n";
    events.step("custom/" + id, id, "running", "reading the " + source_type + " source");
    // Ctrl+C ends a running download and removes its partial file.
    runner::install_build_signal_handlers();
    const DependencyContext context = load_dependency_context(config, run.recipes);
    for (const std::string &note : context.notes)
        add_note(run, note);
    AddedRelease added;
    try
    {
        added = fetch_release(run, options.text("build"), context);
        write_recipe(run, added);
    }
    catch (const std::exception &error)
    {
        events.step("custom/" + id, id, "failed", error.what());
        throw;
    }
    hint_configured_file(run, config);
    events.step("custom/" + id, id, "ok", added.release.version + ", build " + added.build_text);
    write_summary(run, added.release, added.build_text, dependency_summary(added.dependencies));
    return 0;
}
} // namespace

Command register_custom_add_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::custom_add_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_custom_add(*options); }};
}

} // namespace alfs::cli
