#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser
{
/// @brief Kind of Git name a book revision pin can use.
enum class RevisionRefKind : std::uint8_t
{
    Branch,
    Tag,
    Commit
};

/// @brief One branch, tag, or commit of a book checkout.
struct RevisionRef
{
    /// @brief Branch or tag name (without `origin/`), or the short hash of a commit.
    std::string name;
    /// @brief Full hash of the commit the name points to.
    std::string hash;
    /// @brief Commit date (tag date for annotated tags), `YYYY-MM-DD`.
    std::string date;
    /// @brief Subject line of the commit.
    std::string subject;
};

/// @brief Number of entries a revision list reads or shows at a time.
inline constexpr std::size_t kRevisionPageSize = 50;

/// @brief Length of the abbreviated hashes stored as commit pins.
inline constexpr std::size_t kPinnedHashLength = 12;

/// @brief Tells whether a directory holds a Git checkout.
/// @param dir Book checkout directory.
/// @return True when `dir/.git` exists.
/// @throws None.
[[nodiscard]] bool has_book_checkout(const std::filesystem::path &dir);

/// @brief Reads the commit the checkout is at now.
/// @param dir Book checkout directory.
/// @return The commit, or nothing when there is no checkout or Git fails.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::optional<RevisionRef> read_head_commit(const std::filesystem::path &dir);

/// @brief Lists the local and `origin` branches, the most recently committed first.
///
/// @details A branch that exists locally and on `origin` is listed once, as
/// its newer copy; `origin/HEAD` is left out.
///
/// @param dir Book checkout directory.
/// @return Branches; empty without a checkout.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::vector<RevisionRef> list_branches(const std::filesystem::path &dir);

/// @brief Lists the tags that point to commits, the newest first.
/// @param dir Book checkout directory.
/// @return Tags; empty without a checkout.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::vector<RevisionRef> list_tags(const std::filesystem::path &dir);

/// @brief Lists the latest commits of the book's branch, the newest first.
///
/// @details The history starts at `origin/<branch>`, then the local branch,
/// then `origin/HEAD`, then `HEAD`, whichever exists first.
///
/// @param dir Book checkout directory.
/// @param branch Configured branch; empty for the remote's default branch.
/// @param count Most commits to list.
/// @return Commits named by their short hash; empty without a checkout.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::vector<RevisionRef> list_commits(const std::filesystem::path &dir,
                                                    std::string_view branch, std::size_t count);

/// @brief Resolves a revision pin to a commit of the local checkout.
///
/// @details Values that `core::is_valid_book_revision` rejects, such as names
/// starting with `-`, never reach Git. A branch name prefers `origin/<name>`.
///
/// @param dir Book checkout directory.
/// @param value Commit hash, tag, or branch name.
/// @return The commit, named by @p value; nothing when the value is empty,
///         invalid, or unknown to the checkout.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::optional<RevisionRef> resolve_book_revision(const std::filesystem::path &dir,
                                                               std::string_view value);

/// @brief Fetches the branches and tags of `origin` without touching the checkout.
///
/// @details Branches land in `refs/remotes/origin/`. A shallow checkout
/// fetches the last @ref kRevisionPageSize commits of each one. Git never
/// asks for credentials.
///
/// @param dir Book checkout directory.
/// @throws std::runtime_error If there is no checkout or the fetch fails.
void fetch_book_refs(const std::filesystem::path &dir);

/// @brief Keeps the entries whose name, hash, or subject contains a text.
/// @param refs Entries.
/// @param query Text, matched without regard to case; empty keeps every entry.
/// @return Matching entries in their order.
/// @throws None.
[[nodiscard]] std::vector<RevisionRef> filter_revision_refs(const std::vector<RevisionRef> &refs,
                                                            std::string_view query);

/// @brief Formats a commit as `a1b2c3d (2026-12-10) Subject`.
/// @param ref Commit.
/// @return One line.
/// @throws None.
[[nodiscard]] std::string describe_revision(const RevisionRef &ref);

/// @brief Describes how a pin resolves in the checkout, for the revision rows.
///
/// @param dir Book checkout directory.
/// @param value Pin; empty returns an empty text.
/// @return `→ a1b2c3d (date)`, followed by `⚠ checkout differs, run fetch`
///         when the checkout is at another commit, or a warning when the
///         checkout or the revision is missing.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] std::string describe_pin_status(const std::filesystem::path &dir,
                                              std::string_view value);

/// @brief Tells whether a name is a prefix followed by a dotted version number.
/// @param name Branch or tag name, such as `r12.4` or `ml-13.1`.
/// @param prefix Text before the version; may be empty.
/// @return True for names like `<prefix>12.4` or `<prefix>6.1.1`.
/// @throws None.
[[nodiscard]] bool is_release_name(std::string_view name, std::string_view prefix);
} // namespace alfs::parser
