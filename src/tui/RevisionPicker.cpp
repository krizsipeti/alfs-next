#include "alfs/tui/RevisionPicker.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace alfs::tui
{
namespace
{
/// @brief Keeps the entries the policy lists by default.
/// @param refs Branches or tags.
/// @param kind Their kind.
/// @param policy Book policy.
/// @return Listed entries.
/// @throws None.
std::vector<parser::RevisionRef> listed_refs(const std::vector<parser::RevisionRef> &refs,
                                             parser::RevisionRefKind kind,
                                             const parser::BookPolicy &policy)
{
    std::vector<parser::RevisionRef> listed;
    std::ranges::copy_if(refs, std::back_inserter(listed), [&](const parser::RevisionRef &ref)
                         { return policy.lists_revision_ref(kind, ref.name); });
    return listed;
}

/// @brief Formats a count of hidden entries for a list description.
/// @param shown Entries listed by default.
/// @param total Every entry.
/// @param noun Noun in the form matching @p shown.
/// @return Text such as `12 branches (98 more with Show all)`.
/// @throws None.
std::string count_text(std::size_t shown, std::size_t total, const std::string &noun)
{
    std::string text = std::to_string(shown) + " " + noun;
    if (total > shown)
    {
        text += " (" + std::to_string(total - shown) + " more with Show all)";
    }
    return text;
}

/// @brief Appends the direct pins of a checkout: current commit, latest release, prominent branch.
/// @param entries List to extend.
/// @param catalog Refs of the checkout.
/// @param policy Book policy.
/// @param prominent_branch Branch offered directly; may be empty.
/// @throws None.
void append_direct_pins(std::vector<RevisionTypeEntry> &entries, const RevisionCatalog &catalog,
                        const parser::BookPolicy &policy, std::string_view prominent_branch)
{
    if (catalog.head)
    {
        const std::string hash = catalog.head->hash.substr(0, parser::kPinnedHashLength);
        entries.push_back({RevisionAction::Pin,
                           {.value = "Current checkout (" + catalog.head->hash.substr(0, 7) + ")",
                            .description = "The commit checked out now, " + catalog.head->date},
                           hash});
    }
    const auto release = std::ranges::find_if(catalog.tags, [&](const parser::RevisionRef &tag)
                                              { return policy.is_release_tag(tag.name); });
    if (release != catalog.tags.end())
    {
        entries.push_back({RevisionAction::Pin,
                           {.value = "Latest release tag (" + release->name + ")",
                            .description = "Newest stable release, tagged " + release->date},
                           release->name});
    }
    const auto branch = std::ranges::find_if(catalog.branches, [&](const parser::RevisionRef &ref)
                                             { return ref.name == prominent_branch; });
    if (!prominent_branch.empty() && branch != catalog.branches.end())
    {
        entries.push_back({RevisionAction::Pin,
                           {.value = "Branch " + branch->name,
                            .description = "Branch tip, last commit " + branch->date},
                           branch->name});
    }
}
} // namespace

RevisionCatalog read_revision_catalog(const std::filesystem::path &dir)
{
    RevisionCatalog catalog;
    catalog.checkout = parser::has_book_checkout(dir);
    if (!catalog.checkout)
    {
        return catalog;
    }
    catalog.head = parser::read_head_commit(dir);
    catalog.branches = parser::list_branches(dir);
    catalog.tags = parser::list_tags(dir);
    return catalog;
}

std::vector<RevisionTypeEntry> revision_type_entries(const RevisionCatalog &catalog,
                                                     const parser::BookPolicy &policy,
                                                     std::string_view empty_text,
                                                     std::string_view prominent_branch)
{
    std::vector<RevisionTypeEntry> entries = {
        {RevisionAction::ConfiguredBranch,
         {.value = "(" + std::string(empty_text) + ")",
          .description = "No pin: 'fetch' follows the branch tip"},
         ""}};
    const RevisionTypeEntry custom = {.action = RevisionAction::Custom,
                                      .row = {.value = std::string(kCustomChoiceLabel),
                                              .description = "Type a commit, tag, or branch"},
                                      .value = ""};
    if (!catalog.checkout)
    {
        entries.push_back(custom);
        return entries;
    }
    append_direct_pins(entries, catalog, policy, prominent_branch);
    const std::size_t branches =
        listed_refs(catalog.branches, parser::RevisionRefKind::Branch, policy).size();
    const std::size_t tags = listed_refs(catalog.tags, parser::RevisionRefKind::Tag, policy).size();
    entries.push_back({RevisionAction::Branches,
                       {.value = "Branch... (" + std::to_string(branches) + ")",
                        .description = count_text(branches, catalog.branches.size(),
                                                  branches == 1 ? "branch" : "branches")},
                       ""});
    entries.push_back(
        {RevisionAction::Tags,
         {.value = "Tag... (" + std::to_string(tags) + ")",
          .description = count_text(tags, catalog.tags.size(), tags == 1 ? "tag" : "tags")},
         ""});
    entries.push_back(
        {RevisionAction::Commits,
         {.value = "Commit...",
          .description = "The latest " + std::to_string(parser::kRevisionPageSize) + " commits"},
         ""});
    entries.push_back(custom);
    entries.push_back(
        {RevisionAction::Fetch,
         {.value = "Fetch now", .description = "Update refs from origin; checkout stays"},
         ""});
    return entries;
}

std::vector<std::string> format_revision_types(const std::vector<RevisionTypeEntry> &entries)
{
    std::vector<ValueChoice> choices;
    choices.reserve(entries.size());
    for (const RevisionTypeEntry &entry : entries)
    {
        choices.push_back(entry.row);
    }
    return format_value_choices(ValueSetting{.allow_custom = false}, choices);
}

int initial_revision_type(const std::vector<RevisionTypeEntry> &entries, std::string_view current)
{
    const auto match = std::ranges::find_if(
        entries,
        [&](const RevisionTypeEntry &entry)
        {
            return current.empty() ? entry.action == RevisionAction::ConfiguredBranch
                                   : entry.action == RevisionAction::Pin && entry.value == current;
        });
    const auto custom = std::ranges::find_if(entries, [](const RevisionTypeEntry &entry)
                                             { return entry.action == RevisionAction::Custom; });
    const auto chosen = match != entries.end() ? match : custom;
    return chosen == entries.end() ? 0 : static_cast<int>(chosen - entries.begin());
}

void rebuild_revision_list(RevisionList &list, const parser::BookPolicy &policy)
{
    const bool commits = list.kind == parser::RevisionRefKind::Commit;
    const std::vector<parser::RevisionRef> candidates =
        commits || list.show_all ? list.refs : listed_refs(list.refs, list.kind, policy);
    const std::vector<parser::RevisionRef> matches =
        parser::filter_revision_refs(candidates, list.filter);
    list.shown.assign(matches.begin(), matches.begin() + static_cast<std::ptrdiff_t>(
                                                             std::min(list.limit, matches.size())));
    std::vector<ValueChoice> choices;
    choices.reserve(list.shown.size());
    for (const parser::RevisionRef &ref : list.shown)
    {
        choices.push_back({ref.name, commits ? ref.date + "  " + ref.subject : ref.date});
    }
    list.rows = format_value_choices(ValueSetting{.allow_custom = false}, choices);
    list.actions.clear();
    for (std::size_t index = 0; index < list.shown.size(); ++index)
    {
        list.actions.push_back({RevisionRowKind::Ref, index});
    }
    if (list.shown.empty())
    {
        list.rows.emplace_back(list.refs.empty() ? "(none in the local checkout; try Fetch now)"
                                                 : "(nothing matches the filter)");
        list.actions.push_back({RevisionRowKind::None, 0});
    }
    if (matches.size() > list.limit || (commits && list.refs.size() >= list.limit))
    {
        list.rows.push_back("Show " + std::to_string(parser::kRevisionPageSize) + " more...");
        list.actions.push_back({RevisionRowKind::ShowMore, 0});
    }
    if (candidates.size() < list.refs.size())
    {
        list.rows.push_back("Show all (" + std::to_string(list.refs.size() - candidates.size()) +
                            " hidden by the book's filter)");
        list.actions.push_back({RevisionRowKind::ShowAll, 0});
    }
}

std::string revision_pin_value(parser::RevisionRefKind kind, const parser::RevisionRef &ref)
{
    return kind == parser::RevisionRefKind::Commit ? ref.hash.substr(0, parser::kPinnedHashLength)
                                                   : ref.name;
}
} // namespace alfs::tui
