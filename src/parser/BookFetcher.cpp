#include "alfs/parser/BookFetcher.hpp"
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <array>
#include <cerrno>
#include <cstdio>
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
    } // namespace

    std::vector<BookRepoSpec> BookFetcher::default_repos(const core::DistroConfig &cfg)
    {
        return {
            {"LFS", cfg.lfs_dir, cfg.lfs_repo, cfg.lfs_branch},
            {"MLFS", cfg.mlfs_dir, cfg.mlfs_repo, "multilib"},
            {"BLFS", cfg.blfs_dir, cfg.blfs_repo, cfg.blfs_branch},
            {"GLFS", cfg.glfs_dir, cfg.glfs_repo, cfg.glfs_branch},
            {"SLFS", cfg.slfs_dir, cfg.slfs_repo, cfg.slfs_branch}};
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

        fs::path target(repo.target_dir);
        if (fs::exists(target / ".git"))
        {
            if (!repo.branch.empty())
            {
                auto switched = run_process({"git", "-C", repo.target_dir, "switch", repo.branch}, true);
                if (switched.status != 0)
                {
                    const auto local_branch = run_process(
                        {"git", "-C", repo.target_dir, "branch", "--list", repo.branch}, true);
                    if (local_branch.status != 0 || !local_branch.output.empty())
                        throw std::runtime_error("Unable to switch " + repo.name + " to branch '" +
                                                 repo.branch + "': " + switched.output);
                    auto fetched = run_process({"git", "-C", repo.target_dir, "fetch", "--depth", "1",
                                                "origin", repo.branch}, true);
                    if (fetched.status != 0)
                        throw std::runtime_error("Failed to fetch branch " + repo.branch + " for " +
                                                 repo.name + ": " + fetched.output);
                    require_success({"git", "-C", repo.target_dir, "switch", "--track", "-c",
                                     repo.branch, "origin/" + repo.branch},
                                    "Failed to switch " + repo.name + " to branch " + repo.branch);
                }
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
        else
        {
            std::cout << "[" << repo.name << "] Cloning " << repo.repo_url
                      << " -> " << repo.target_dir << "...\n";
            if (target.has_parent_path())
            {
                fs::create_directories(target.parent_path());
            }

            std::vector<std::string> args = {"git", "clone", "--depth", "1"};
            if (!repo.branch.empty())
            {
                args.insert(args.end(), {"--branch", repo.branch});
            }
            args.insert(args.end(), {repo.repo_url, repo.target_dir});
            if (run_process(args).status != 0)
                throw std::runtime_error("Failed to clone " + repo.name + " from " + repo.repo_url);
        }
    }

    void BookFetcher::validate_repositories(const core::DistroConfig &cfg)
    {
        if (!core::is_supported_profile(cfg.profile))
            throw std::runtime_error("Unsupported build profile '" + cfg.profile + "'.");

        for (const auto &repo : default_repos(cfg))
        {
            if (repo.name == "MLFS" && !core::profile_uses_mlfs_base(cfg.profile))
                continue;
            if (repo.branch.empty())
                continue;
            if (!fs::exists(fs::path(repo.target_dir) / ".git"))
                throw std::runtime_error(repo.name + " must be fetched from branch '" + repo.branch +
                                         "' for profile " + cfg.profile + ".");
            const auto result = run_process(
                {"git", "-C", repo.target_dir, "branch", "--show-current"}, true);
            if (result.status != 0)
                throw std::runtime_error("Unable to inspect the checked-out branch for " + repo.name + ".");
            std::string branch = result.output;
            while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r'))
                branch.pop_back();
            if (branch != repo.branch)
                throw std::runtime_error(repo.name + " is on branch '" + branch + "', but profile " +
                                         cfg.profile + " requires branch '" + repo.branch +
                                         "'. Run fetch --config <file> first.");
        }
    }

    std::string BookFetcher::current_revision(const BookRepoSpec &repo)
    {
        const auto result = run_process(
            {"git", "-C", repo.target_dir, "rev-parse", "HEAD"}, true);
        if (result.status != 0)
            throw std::runtime_error("Unable to read the current revision for " + repo.name + ".");
        std::string revision = result.output;
        while (!revision.empty() && (revision.back() == '\n' || revision.back() == '\r'))
            revision.pop_back();
        return revision;
    }
} // namespace alfs::parser
