#include "alfs/parser/BookFetcher.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string_view>

#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace alfs::parser
{
namespace
{
struct ProcessResult
{
    int status = -1;
    std::string output;
};

ProcessResult run_process(const std::vector<std::string> &args, bool capture_output = false)
{
    int pipe_fds[2] = {-1, -1};
    if (capture_output && pipe(pipe_fds) != 0)
        throw std::runtime_error("Unable to create pipe for git command.");

    pid_t pid = fork();
    if (pid < 0)
    {
        if (capture_output)
        {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
        }
        throw std::runtime_error("Unable to start git command.");
    }
    if (pid == 0)
    {
        if (capture_output)
        {
            close(pipe_fds[0]);
            dup2(pipe_fds[1], STDOUT_FILENO);
            dup2(pipe_fds[1], STDERR_FILENO);
            close(pipe_fds[1]);
        }
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data());
        std::perror("git");
        _exit(127);
    }

    ProcessResult result;
    if (capture_output)
    {
        close(pipe_fds[1]);
        std::array<char, 4096> buffer{};
        ssize_t count = 0;
        while ((count = read(pipe_fds[0], buffer.data(), buffer.size())) > 0)
            result.output.append(buffer.data(), static_cast<size_t>(count));
        close(pipe_fds[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
            throw std::runtime_error("Unable to wait for git command.");
    }
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    return result;
}

void require_success(const std::vector<std::string> &args, const std::string &message)
{
    const auto result = run_process(args, true);
    if (result.status != 0)
        throw std::runtime_error(message + (result.output.empty() ? "" : ": " + result.output));
}

/// @brief Removes the trailing line breaks of Git output.
///
/// @param text Command output.
/// @return The text without trailing `\n` and `\r`.
/// @throws None.
std::string trim_line_end(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
    return text;
}

/// @brief Fetches what a pinned revision may need: tags, branches, and full history.
///
/// @details A shallow checkout is deepened, because an older commit is not in
/// it. A commit that no branch or tag reaches is fetched by name as a last try.
///
/// @param repo Pinned repository with an existing checkout.
/// @return The commit the fetch by name brought (from its own FETCH_HEAD), or
///         empty when that fetch was not needed or found nothing.
/// @throws std::runtime_error If fetching fails.
std::string fetch_for_revision(const BookRepoSpec &repo)
{
    std::cout << "[" << repo.name << "] Fetching revision " << repo.revision << "...\n";
    const auto shallow =
        run_process({"git", "-C", repo.target_dir, "rev-parse", "--is-shallow-repository"}, true);
    std::vector<std::string> args = {"git", "-C", repo.target_dir, "fetch", "--tags"};
    if (shallow.status == 0 && trim_line_end(shallow.output) == "true")
        args.emplace_back("--unshallow");
    args.emplace_back("origin");
    require_success(args, "Failed to fetch " + repo.name + " from origin");
    if (!BookFetcher::resolve_revision(repo).empty())
        return {};
    // FETCH_HEAD is read only after this fetch succeeded: the fetch above
    // also wrote it, and that commit is not the pinned revision.
    if (run_process({"git", "-C", repo.target_dir, "fetch", "origin", repo.revision}, true)
            .status != 0)
        return {};
    const auto fetched = run_process(
        {"git", "-C", repo.target_dir, "rev-parse", "--verify", "--quiet", "FETCH_HEAD^{commit}"},
        true);
    return fetched.status == 0 ? trim_line_end(fetched.output) : std::string{};
}

/// @brief Detaches a checkout at its pinned revision, fetching it when needed.
///
/// @param repo Pinned repository with an existing checkout.
/// @param update_existing Whether to fetch even when the revision is present.
/// @throws std::runtime_error If the revision cannot be found or checked out.
void checkout_pinned_revision(const BookRepoSpec &repo, bool update_existing)
{
    std::string fetched;
    if (update_existing || BookFetcher::resolve_revision(repo).empty())
        fetched = fetch_for_revision(repo);
    std::string commit = BookFetcher::resolve_revision(repo);
    if (commit.empty())
        commit = fetched;
    if (commit.empty())
        throw std::runtime_error(repo.name + " has no commit, tag, or branch '" + repo.revision +
                                 "' in " + repo.repo_url + ".");
    require_success({"git", "-C", repo.target_dir, "checkout", "--quiet", "--detach", commit},
                    "Failed to check out " + repo.name + " revision " + repo.revision);
    std::cout << "[" << repo.name << "] Pinned to " << repo.revision << " (" << commit << ")\n";
}

/// @brief Switches an existing checkout to its configured branch, fetching it when needed.
///
/// @param repo Repository with a non-empty branch and an existing checkout.
/// @throws std::runtime_error If the branch cannot be fetched or switched to.
void switch_to_branch(const BookRepoSpec &repo)
{
    auto switched = run_process({"git", "-C", repo.target_dir, "switch", repo.branch}, true);
    if (switched.status == 0)
        return;
    const auto local_branch =
        run_process({"git", "-C", repo.target_dir, "branch", "--list", repo.branch}, true);
    if (local_branch.status != 0 || !local_branch.output.empty())
        throw std::runtime_error("Unable to switch " + repo.name + " to branch '" + repo.branch +
                                 "': " + switched.output);
    auto fetched = run_process(
        {"git", "-C", repo.target_dir, "fetch", "--depth", "1", "origin", repo.branch}, true);
    if (fetched.status != 0)
        throw std::runtime_error("Failed to fetch branch " + repo.branch + " for " + repo.name +
                                 ": " + fetched.output);
    require_success({"git", "-C", repo.target_dir, "switch", "--track", "-c", repo.branch,
                     "origin/" + repo.branch},
                    "Failed to switch " + repo.name + " to branch " + repo.branch);
}

/// @brief Clones a book repository; a pinned one with full history, then detached.
///
/// @param repo Repository to clone.
/// @throws std::runtime_error If cloning or checking out the revision fails.
void clone_repo(const BookRepoSpec &repo)
{
    std::cout << "[" << repo.name << "] Cloning " << repo.repo_url << " -> " << repo.target_dir
              << "...\n";
    const fs::path target(repo.target_dir);
    if (target.has_parent_path())
        fs::create_directories(target.parent_path());

    // --progress keeps Git's progress lines when the output is a pipe (the menu shows them).
    std::vector<std::string> args = {"git", "clone", "--progress"};
    if (repo.revision.empty())
        args.insert(args.end(), {"--depth", "1"});
    if (!repo.branch.empty())
        args.insert(args.end(), {"--branch", repo.branch});
    // "--" keeps a repository or directory that starts with '-' from being read as an option.
    args.insert(args.end(), {"--", repo.repo_url, repo.target_dir});
    if (run_process(args).status != 0)
        throw std::runtime_error("Failed to clone " + repo.name + " from " + repo.repo_url);
    if (!repo.revision.empty())
        checkout_pinned_revision(repo, false);
}

/// @brief Checks that a checkout is at its pinned revision or on its configured branch.
///
/// @param repo Repository with a pin or a branch and an existing checkout.
/// @param profile Active profile, named in the error.
/// @throws std::runtime_error If the checkout is elsewhere or cannot be inspected.
void require_checkout_matches(const BookRepoSpec &repo, const std::string &profile)
{
    if (!repo.revision.empty())
    {
        const std::string pinned = BookFetcher::resolve_revision(repo);
        const std::string head = BookFetcher::current_revision(repo);
        if (pinned.empty() || pinned != head)
            throw std::runtime_error(repo.name + " is at " + head + ", but [books] pins it to '" +
                                     repo.revision + "'. Run fetch --config <file> first.");
        return;
    }
    const auto result =
        run_process({"git", "-C", repo.target_dir, "branch", "--show-current"}, true);
    if (result.status != 0)
        throw std::runtime_error("Unable to inspect the checked-out branch for " + repo.name + ".");
    const std::string branch = trim_line_end(result.output);
    if (branch != repo.branch)
        throw std::runtime_error(repo.name + " is on branch '" + branch + "', but profile " +
                                 profile + " requires branch '" + repo.branch +
                                 "'. Run fetch --config <file> first.");
}

/// @brief Checks that a base-book checkout matches the profile's base system.
///
/// @details The multilib branch builds the 32-bit libraries unconditionally,
/// so the MLFS base must be a multilib checkout and the LFS base must not
/// be one. Glibc's page tells them apart: only the multilib book installs a
/// `/usr/lib32` copy. Checkouts without that page (unknown layout) pass.
/// @param repo LFS or MLFS repository with an existing checkout.
/// @param profile Active profile, named in the error.
/// @throws std::runtime_error If the checkout is the wrong flavour of the book.
void require_base_book_flavour(const BookRepoSpec &repo, const std::string &profile)
{
    const fs::path root(repo.target_dir);
    fs::path glibc_page = root / "chapter08" / "glibc.xml";
    if (!fs::exists(glibc_page))
        glibc_page = root / "chapter06" / "glibc.xml";
    std::ifstream input(glibc_page);
    if (!input)
        return;
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const bool multilib = text.find("/usr/lib32") != std::string::npos;
    const bool wants_multilib = repo.name == "MLFS";
    if (multilib == wants_multilib)
        return;
    const std::string where =
        repo.revision.empty() ? "branch '" + repo.branch + "'" : "revision '" + repo.revision + "'";
    if (wants_multilib)
        throw std::runtime_error("MLFS checkout " + repo.target_dir + " (" + where +
                                 ") has no multilib (lib32) instructions, but profile " + profile +
                                 " needs them. Pin mlfs_revision to a multilib revision such as "
                                 "'ml-13.1', or leave it empty to follow the 'multilib' branch.");
    throw std::runtime_error("LFS checkout " + repo.target_dir + " (" + where +
                             ") is a multilib book, but profile " + profile +
                             " builds the 64-bit LFS base. Use an MLFS profile, or pin "
                             "lfs_revision to a non-multilib revision such as '13.1'.");
}
} // namespace

std::vector<BookRepoSpec> BookFetcher::default_repos(const core::DistroConfig &cfg)
{
    return {{"LFS", cfg.lfs_dir, cfg.lfs_repo, cfg.lfs_branch, cfg.lfs_revision},
            {"MLFS", cfg.mlfs_dir, cfg.mlfs_repo, "multilib", cfg.mlfs_revision},
            {"BLFS", cfg.blfs_dir, cfg.blfs_repo, cfg.blfs_branch, cfg.blfs_revision},
            {"GLFS", cfg.glfs_dir, cfg.glfs_repo, cfg.glfs_branch, cfg.glfs_revision},
            {"SLFS", cfg.slfs_dir, cfg.slfs_repo, cfg.slfs_branch, cfg.slfs_revision}};
}

void BookFetcher::sync_all(const core::DistroConfig &cfg, bool update_existing)
{
    for (const auto &repo : default_repos(cfg))
    {
        sync_repo(repo, update_existing);
    }
}

void BookFetcher::sync_repo(const BookRepoSpec &repo, bool update_existing)
{
    if (repo.target_dir.empty())
    {
        return;
    }
    if (!core::is_valid_book_revision(repo.revision))
    {
        throw std::runtime_error(repo.name + " revision '" + repo.revision +
                                 "' is not a commit, tag, or branch name.");
    }
    // Branches reach `git switch` and `git fetch` as positional arguments.
    if (!core::is_valid_book_revision(repo.branch))
        throw std::runtime_error(repo.name + " branch '" + repo.branch + "' is not a branch name.");
    if (repo.repo_url.starts_with('-'))
        throw std::runtime_error(repo.name + " repository '" + repo.repo_url +
                                 "' is not a repository URL or path.");
    if (!fs::exists(fs::path(repo.target_dir) / ".git"))
    {
        clone_repo(repo);
        return;
    }
    if (!repo.revision.empty())
    {
        checkout_pinned_revision(repo, update_existing);
        return;
    }
    if (!repo.branch.empty())
    {
        switch_to_branch(repo);
    }
    if (update_existing)
    {
        std::cout << "[" << repo.name << "] Updating " << repo.target_dir << "...\n";
        require_success({"git", "-C", repo.target_dir, "pull", "--ff-only"},
                        "Failed to update " + repo.name + " in " + repo.target_dir);
    }
    else
    {
        std::cout << "[" << repo.name << "] Already present at " << repo.target_dir
                  << " (use --update to pull)\n";
    }
}

void BookFetcher::validate_repositories(const core::DistroConfig &cfg)
{
    if (!core::is_supported_profile(cfg.profile))
        throw std::runtime_error("Unsupported build profile '" + cfg.profile + "'.");

    const std::string_view base_book = core::profile_uses_mlfs_base(cfg.profile) ? "MLFS" : "LFS";
    for (const auto &repo : default_repos(cfg))
    {
        const bool is_base_book = repo.name == "LFS" || repo.name == "MLFS";
        if (is_base_book && repo.name != base_book)
            continue;
        const bool fetched = fs::exists(fs::path(repo.target_dir) / ".git");
        if (!repo.branch.empty() || !repo.revision.empty())
        {
            if (!fetched)
                throw std::runtime_error(repo.name + " must be fetched from " +
                                         (repo.revision.empty() ? "branch '" + repo.branch
                                                                : "revision '" + repo.revision) +
                                         "' for profile " + cfg.profile + ".");
            require_checkout_matches(repo, cfg.profile);
        }
        if (is_base_book && fetched)
            require_base_book_flavour(repo, cfg.profile);
    }
}

std::string BookFetcher::current_revision(const BookRepoSpec &repo)
{
    const auto result = run_process({"git", "-C", repo.target_dir, "rev-parse", "HEAD"}, true);
    if (result.status != 0)
        throw std::runtime_error("Unable to read the current revision for " + repo.name + ".");
    return trim_line_end(result.output);
}

std::map<std::string, std::string> BookFetcher::current_revisions(const core::DistroConfig &cfg)
{
    std::map<std::string, std::string> revisions;
    for (const auto &repo : default_repos(cfg))
    {
        if (repo.target_dir.empty() || !fs::exists(fs::path(repo.target_dir) / ".git"))
            continue;
        std::string key = repo.name;
        std::ranges::transform(key, key.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::tolower(ch)); });
        revisions[key] = current_revision(repo);
    }
    return revisions;
}

std::string BookFetcher::resolve_revision(const BookRepoSpec &repo)
{
    // The check keeps option-like names away from Git (older Git has no
    // --end-of-options for rev-parse).
    if (repo.revision.empty() || !core::is_valid_book_revision(repo.revision))
        return {};
    for (const std::string &candidate : {"origin/" + repo.revision, repo.revision})
    {
        const auto result = run_process({"git", "-C", repo.target_dir, "rev-parse", "--verify",
                                         "--quiet", candidate + "^{commit}"},
                                        true);
        if (result.status == 0)
            return trim_line_end(result.output);
    }
    return {};
}
} // namespace alfs::parser
