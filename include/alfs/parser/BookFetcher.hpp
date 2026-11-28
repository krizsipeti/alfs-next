#pragma once
#include "alfs/core/Config.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace alfs::parser
{
    struct BookRepoSpec
    {
        std::string name;
        std::string target_dir;
        std::string repo_url;
        std::string branch; // Optional: empty means default branch
    };

    class BookFetcher
    {
    public:
        static std::vector<BookRepoSpec> default_repos(const core::DistroConfig &cfg);
        static void sync_all(const core::DistroConfig &cfg, bool update_existing = false);
        static void sync_repo(const BookRepoSpec &repo, bool update_existing = false);
        static void validate_repositories(const core::DistroConfig &cfg);
        static std::string current_revision(const BookRepoSpec &repo);
    };
} // namespace alfs::parser
