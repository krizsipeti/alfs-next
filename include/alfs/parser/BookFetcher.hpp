#pragma once
#include "alfs/core/Config.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace alfs::parser
{
    /// @brief Describes a book repository and its local checkout target.
    struct BookRepoSpec
    {
        std::string name;
        std::string target_dir;
        std::string repo_url;
        std::string branch; // Optional: empty means default branch
    };

    /// @brief Clones, updates, and validates configured book repositories.
    class BookFetcher
    {
    public:
        /// @brief Returns repository settings for all configured books.
        ///
        /// @param cfg Distribution configuration containing repository paths and branches.
        /// @return Repository specifications in canonical book order.
        static std::vector<BookRepoSpec> default_repos(const core::DistroConfig &cfg);

        /// @brief Synchronizes every configured book repository.
        ///
        /// @param cfg Distribution configuration containing repository settings.
        /// @param update_existing Whether existing checkouts should be updated.
        /// @throws std::runtime_error If cloning or updating a repository fails.
        static void sync_all(const core::DistroConfig &cfg, bool update_existing = false);

        /// @brief Clones or updates one book repository.
        ///
        /// @param repo Repository to synchronize.
        /// @param update_existing Whether an existing checkout should be updated.
        /// @throws std::runtime_error If repository synchronization fails.
        static void sync_repo(const BookRepoSpec &repo, bool update_existing = false);

        /// @brief Verifies that repositories required by the selected profile are available.
        ///
        /// @param cfg Distribution configuration with profile and checkout paths.
        /// @throws std::runtime_error If a required checkout is missing or invalid.
        static void validate_repositories(const core::DistroConfig &cfg);

        /// @brief Reads the current Git revision of a checked-out repository.
        ///
        /// @param repo Repository checkout whose revision is requested.
        /// @return The current commit hash.
        /// @throws std::runtime_error If Git cannot inspect the checkout.
        static std::string current_revision(const BookRepoSpec &repo);
    };
} // namespace alfs::parser
