#pragma once

#include "alfs/parser/BookPolicy.hpp"
#include "alfs/parser/BookRefs.hpp"
#include "alfs/tui/ValueSetting.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief What an entry of the revision type list does.
enum class RevisionAction : std::uint8_t
{
    /// @brief Stores the empty value: follow the configured branch.
    ConfiguredBranch,
    /// @brief Stores the entry's value directly (current checkout, latest release, multilib).
    Pin,
    /// @brief Opens the branch list.
    Branches,
    /// @brief Opens the tag list.
    Tags,
    /// @brief Opens the commit list.
    Commits,
    /// @brief Opens the text dialog.
    Custom,
    /// @brief Fetches the refs of `origin` and refreshes the dialog.
    Fetch
};

/// @brief One entry of the revision type list.
struct RevisionTypeEntry
{
    /// @brief What Enter does.
    RevisionAction action = RevisionAction::Custom;
    /// @brief Shown text and its description.
    ValueChoice row;
    /// @brief Pin stored by RevisionAction::Pin.
    std::string value;
};

/// @brief Branches, tags, and the current commit of a book checkout, read when a picker opens.
struct RevisionCatalog
{
    /// @brief Whether the book has a checkout.
    bool checkout = false;
    /// @brief Commit the checkout is at.
    std::optional<parser::RevisionRef> head;
    /// @brief Every branch, the newest first.
    std::vector<parser::RevisionRef> branches;
    /// @brief Every tag, the newest first.
    std::vector<parser::RevisionRef> tags;
};

/// @brief Reads a book checkout's branches, tags, and current commit.
/// @param dir Book checkout directory.
/// @return The catalog; only `checkout = false` when there is no checkout.
/// @throws std::runtime_error If Git cannot be started.
[[nodiscard]] RevisionCatalog read_revision_catalog(const std::filesystem::path &dir);

/// @brief Builds the type list of a book's revision picker.
///
/// @details Without a checkout only the configured branch and "Custom value..."
/// are offered. Otherwise the current checkout, the newest release tag of the
/// policy, @p prominent_branch when it exists, the branch, tag, and commit
/// lists, "Custom value...", and "Fetch now" follow.
///
/// @param catalog Refs of the checkout.
/// @param policy Book policy that picks the shown branches, tags, and release tags.
/// @param empty_text Meaning of the empty value, such as `configured branch`.
/// @param prominent_branch Branch offered directly (MLFS: `multilib`); may be empty.
/// @return Entries in display order.
/// @throws None.
[[nodiscard]] std::vector<RevisionTypeEntry>
revision_type_entries(const RevisionCatalog &catalog, const parser::BookPolicy &policy,
                      std::string_view empty_text, std::string_view prominent_branch);

/// @brief Formats the type list with the descriptions in one column.
/// @param entries Entries from revision_type_entries().
/// @return One row per entry.
/// @throws None.
[[nodiscard]] std::vector<std::string>
format_revision_types(const std::vector<RevisionTypeEntry> &entries);

/// @brief Returns the type entry to highlight for the current pin.
/// @param entries Entries from revision_type_entries().
/// @param current Current pin.
/// @return The configured-branch entry for an empty pin, the entry storing
///         @p current, otherwise "Custom value...".
/// @throws None.
[[nodiscard]] int initial_revision_type(const std::vector<RevisionTypeEntry> &entries,
                                        std::string_view current);

/// @brief What a row of a revision list does.
enum class RevisionRowKind : std::uint8_t
{
    /// @brief Picks `RevisionList::shown[index]`.
    Ref,
    /// @brief Shows the next @ref parser::kRevisionPageSize entries.
    ShowMore,
    /// @brief Lists the branches or tags the book policy hides.
    ShowAll,
    /// @brief Information only.
    None
};

/// @brief One row of a revision list.
struct RevisionListRow
{
    /// @brief What Enter does.
    RevisionRowKind kind = RevisionRowKind::None;
    /// @brief Index into `RevisionList::shown` for RevisionRowKind::Ref.
    std::size_t index = 0;
};

/// @brief The branch, tag, or commit list of a revision picker and its view state.
struct RevisionList
{
    /// @brief Listed kind.
    parser::RevisionRefKind kind = parser::RevisionRefKind::Branch;
    /// @brief Every loaded entry, the newest first.
    std::vector<parser::RevisionRef> refs;
    /// @brief Most entries shown.
    std::size_t limit = parser::kRevisionPageSize;
    /// @brief Whether the entries the book policy hides are listed too.
    bool show_all = false;
    /// @brief Typed filter text.
    std::string filter;
    /// @brief Entries currently listed, filled by rebuild_revision_list().
    std::vector<parser::RevisionRef> shown;
    /// @brief Row actions, parallel to @ref rows.
    std::vector<RevisionListRow> actions;
    /// @brief Formatted rows.
    std::vector<std::string> rows;
};

/// @brief Recomputes the shown entries and rows after the refs, filter, limit, or show_all changed.
///
/// @details Branches and tags the policy hides are left out until `show_all`;
/// a "Show all" row says how many. Commits show their date and subject.
/// "Show 50 more..." follows when more entries match, or when the commit list
/// may continue past the loaded ones.
///
/// @param list List to update.
/// @param policy Book policy.
/// @throws None.
void rebuild_revision_list(RevisionList &list, const parser::BookPolicy &policy);

/// @brief Returns the pin stored for a listed entry.
/// @param kind Listed kind.
/// @param ref Entry.
/// @return The branch or tag name, or the commit hash shortened to
///         @ref parser::kPinnedHashLength characters.
/// @throws None.
[[nodiscard]] std::string revision_pin_value(parser::RevisionRefKind kind,
                                             const parser::RevisionRef &ref);
} // namespace alfs::tui
