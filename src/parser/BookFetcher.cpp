#include "alfs/parser/BookFetcher.hpp"
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace alfs::parser
{
    std::vector<BookRepoSpec> BookFetcher::default_repos(const core::DistroConfig &cfg)
    {
        return {
            {"LFS", cfg.lfs_dir, cfg.lfs_repo, cfg.lfs_branch},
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
            if (update_existing)
            {
                std::cout << "[" << repo.name << "] Updating " << repo.target_dir << "...\n";
                std::string cmd = "git -C \"" + repo.target_dir + "\" pull --ff-only";
                if (std::system(cmd.c_str()) != 0)
                {
                    throw std::runtime_error("Failed to update " + repo.name + " in " + repo.target_dir);
                }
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

            std::string cmd = "git clone --depth 1";
            if (!repo.branch.empty())
            {
                cmd += " --branch \"" + repo.branch + "\"";
            }
            cmd += " \"" + repo.repo_url + "\" \"" + repo.target_dir + "\"";

            if (std::system(cmd.c_str()) != 0)
            {
                throw std::runtime_error("Failed to clone " + repo.name + " from " + repo.repo_url);
            }
        }
    }
} // namespace alfs::parser
