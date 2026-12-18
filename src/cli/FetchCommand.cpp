#include "alfs/core/CommandCatalog.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/runner/EventStream.hpp"

#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Clones or updates one book and reports it as a `step` event.
/// @param repo Book repository.
/// @param update Pull an existing checkout.
/// @throws std::runtime_error If the repository cannot be cloned or updated.
void fetch_book(const parser::BookRepoSpec &repo, bool update)
{
    runner::EventStream &events = runner::EventStream::process();
    const std::string id = "book/" + repo.name;
    const bool present = std::filesystem::exists(std::filesystem::path(repo.target_dir) / ".git");
    events.step(id, repo.name, "running",
                present ? (update ? "updating " : "checking ") + repo.target_dir
                        : "cloning " + repo.repo_url);
    try
    {
        parser::BookFetcher::sync_repo(repo, update);
    }
    catch (const std::exception &error)
    {
        events.step(id, repo.name, "failed", error.what());
        throw;
    }
    events.step(id, repo.name, "ok",
                "at " + parser::BookFetcher::current_revision(repo).substr(0, 12));
}

/// @brief Clones missing book repositories, optionally pulling existing ones.
///
/// @details Each book is a `step` event, and a `progress` event counts the books done.
/// Then a `[system].kernel_version` other than `book` is resolved into the version lock.
///
/// @param options Parsed options (see `core::fetch_command_spec`).
/// @return Exit code 0.
/// @throws std::runtime_error If a repository cannot be cloned or updated.
int run_fetch(const core::OptionValues &options)
{
    const core::DistroConfig config = load_config_option(options);
    std::vector<parser::BookRepoSpec> repos = parser::BookFetcher::default_repos(config);
    std::erase_if(repos, [](const parser::BookRepoSpec &repo) { return repo.target_dir.empty(); });
    runner::ProgressSnapshot progress;
    progress.total = repos.size();
    for (const parser::BookRepoSpec &repo : repos)
    {
        progress.node_id = repo.name;
        progress.step = "fetch";
        runner::EventStream::process().progress(progress);
        fetch_book(repo, options.flag("update"));
        ++progress.done;
    }
    progress.node_id.clear();
    progress.step.clear();
    runner::EventStream::process().progress(progress);
    resolve_kernel_version(config);
    return 0;
}
} // namespace

Command register_fetch_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::fetch_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_fetch(*options); }};
}

} // namespace alfs::cli
