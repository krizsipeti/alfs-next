#pragma once
#include "alfs/core/Config.hpp"

#include <filesystem>
#include <map>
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
    /// @brief Optional commit, tag, or branch the checkout is pinned to (detached);
    ///        takes precedence over @ref branch.
    std::string revision;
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
    /// @details A repository with a pinned @ref BookRepoSpec::revision is cloned
    /// with its full history and detached at that revision; an existing
    /// checkout fetches the revision when it does not have it (or always with
    /// @p update_existing, so a pinned branch moves to its remote tip).
    ///
    /// @param repo Repository to synchronize.
    /// @param update_existing Whether an existing checkout should be updated.
    /// @throws std::runtime_error If repository synchronization fails.
    static void sync_repo(const BookRepoSpec &repo, bool update_existing = false);

    /// @brief Verifies that repositories required by the selected profile are available.
    ///
    /// @details A book with a pinned revision must be checked out at exactly
    /// that commit; otherwise a configured branch must be the current branch.
    /// Of LFS and MLFS only the profile's base book is checked, and it must be
    /// the right flavour: the MLFS checkout a multilib (lib32) book, the LFS
    /// checkout not one.
    ///
    /// @param cfg Distribution configuration with profile and checkout paths.
    /// @throws std::runtime_error If a required checkout is missing, on another
    ///         branch, not at its pinned revision, or the wrong flavour of the book.
    static void validate_repositories(const core::DistroConfig &cfg);

    /// @brief Reads the current Git revision of a checked-out repository.
    ///
    /// @param repo Repository checkout whose revision is requested.
    /// @return The current commit hash.
    /// @throws std::runtime_error If Git cannot inspect the checkout.
    static std::string current_revision(const BookRepoSpec &repo);

    /// @brief Reads the current commit of every configured book that has a checkout.
    ///
    /// @param cfg Distribution settings naming the book checkouts.
    /// @return Commit per book, keyed by the lower-case book name (`lfs`, `blfs`, ...), as
    ///         stored in `core::BuildPlan::book_revisions`.
    /// @throws std::runtime_error If Git cannot inspect a checkout.
    static std::map<std::string, std::string> current_revisions(const core::DistroConfig &cfg);

    /// @brief Resolves the repository's pinned revision to a commit in its checkout.
    ///
    /// @details A branch name prefers the remote-tracking `origin/<name>`, so
    /// a fetched branch pin follows the remote.
    ///
    /// @param repo Repository checkout with a non-empty @ref BookRepoSpec::revision.
    /// @return The commit hash, or an empty string when the checkout lacks the revision
    ///         or the revision is not a valid name (`core::is_valid_book_revision`).
    /// @throws std::runtime_error If Git cannot be started.
    static std::string resolve_revision(const BookRepoSpec &repo);
};
} // namespace alfs::parser
