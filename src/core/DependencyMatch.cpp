#include "alfs/core/DependencyMatch.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/UpstreamVersion.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <ios>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DependencyScanDetail.hpp"

namespace alfs::core
{

namespace
{
/// @brief Name tiers of the package index, tried in order: page IDs, package names, and the
///        names of source archives and group members.
constexpr std::size_t kNameTiers = 3;

/// @brief Ranks the book of a package when several books have a name: smaller wins.
/// @param book Book of the package.
/// @return 0 for the base system, then BLFS, GLFS, SLFS, and the custom packages.
/// @throws None.
int book_rank(BookSource book)
{
    switch (book)
    {
    case BookSource::LFS:
    case BookSource::MLFS:
        return 0;
    case BookSource::BLFS:
        return 1;
    case BookSource::GLFS:
        return 2;
    case BookSource::SLFS:
        return 3;
    case BookSource::Custom:
        return 4;
    }
    return 5;
}

/// @brief Finds where the version suffix of a dependency name starts.
/// @param name Name in lower case, such as `glib-2.0` or `libpcre2-8`.
/// @return The index of the `-` before a suffix of digits and dots that starts with a digit,
///         or `npos` when the name has none.
/// @throws None.
std::size_t version_suffix_start(std::string_view name)
{
    const std::size_t dash = name.rfind('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 >= name.size() ||
        std::isdigit(static_cast<unsigned char>(name[dash + 1])) == 0)
        return std::string_view::npos;
    const bool numeric = std::ranges::all_of(name.substr(dash + 1), [](unsigned char ch)
                                             { return std::isdigit(ch) != 0 || ch == '.'; });
    return numeric ? dash : std::string_view::npos;
}

/// @brief Returns the spellings of a dependency name that the package index is asked for.
/// @param name Name as written.
/// @return Normal names, most specific first: the name, without its version suffix (with
///         and without the major version), without `+`, and with the `lib` prefix toggled.
/// @throws std::bad_alloc If memory runs out.
std::vector<std::string> name_candidates(std::string_view name)
{
    std::vector<std::string> spellings;
    const auto add = [&spellings](std::string spelling)
    {
        if (!spelling.empty() && std::ranges::find(spellings, spelling) == spellings.end())
            spellings.push_back(std::move(spelling));
    };
    const std::string lower = detail::lower_text(name);
    add(lower);
    if (const std::size_t dash = version_suffix_start(lower); dash != std::string::npos)
    {
        const std::string stem = lower.substr(0, dash);
        const std::string version = lower.substr(dash + 1);
        add(stem + version.substr(0, version.find('.')));
        add(stem);
    }
    // Each step adds variants of the spellings before it; the copies keep the loops off the
    // vector they grow.
    for (std::string plain : std::vector<std::string>(spellings))
    {
        std::erase(plain, '+');
        add(std::move(plain));
    }
    for (const std::string &spelling : std::vector<std::string>(spellings))
        add(spelling.starts_with("lib") && spelling.size() > 3 ? spelling.substr(3)
                                                               : "lib" + spelling);
    std::vector<std::string> candidates;
    for (const std::string &spelling : spellings)
    {
        std::string normal = normal_dependency_name(spelling);
        if (std::ranges::find(candidates, normal) == candidates.end())
            candidates.push_back(std::move(normal));
    }
    return candidates;
}

/// @brief The loaded packages by the names that lead to them.
class PackageIndex
{
public:
    /// @brief Indexes the buildable packages.
    /// @param packages Loaded nodes.
    /// @param self_node_id Node that is never indexed.
    /// @throws std::bad_alloc If memory runs out.
    PackageIndex(const std::vector<PackageNode> &packages, std::string_view self_node_id)
    {
        for (const PackageNode &node : packages)
        {
            if (!node.buildable || node.node_id == self_node_id)
                continue;
            add(0, node.xml_id, node);
            add(1, versionless_name(node.name), node);
            for (const SourceArtifact &artifact : node.artifacts)
            {
                const std::string_view filename = artifact.filename;
                if (const std::string_view suffix = source_archive_suffix(filename);
                    !suffix.empty())
                    add(2, versionless_name(filename.substr(0, filename.size() - suffix.size())),
                        node);
            }
            for (const GroupMember &member : group_members(node))
                add(2, member.name, node);
        }
    }

    /// @brief Finds a package by its page ID.
    /// @param xml_id Page ID such as `glib2`.
    /// @return The package, or null when none has the ID.
    /// @throws std::bad_alloc If memory runs out.
    [[nodiscard]] const PackageNode *page(std::string_view xml_id) const
    {
        const auto found = tiers_.front().find(normal_dependency_name(xml_id));
        return found == tiers_.front().end() ? nullptr : found->second;
    }

    /// @brief Finds the package of the first spelling that a tier knows, tier by tier.
    /// @param candidates Normal spellings, most specific first.
    /// @return The package, or null when no tier knows a spelling.
    /// @throws None.
    [[nodiscard]] const PackageNode *find(const std::vector<std::string> &candidates) const
    {
        for (const auto &tier : tiers_)
        {
            for (const std::string &candidate : candidates)
            {
                if (const auto found = tier.find(candidate); found != tier.end())
                    return found->second;
            }
        }
        return nullptr;
    }

private:
    /// @brief Adds a name of a package to a tier; of several books the best ranked keeps it.
    /// @param tier Tier index.
    /// @param name Name as written.
    /// @param node Package.
    /// @throws std::bad_alloc If memory runs out.
    void add(std::size_t tier, std::string_view name, const PackageNode &node)
    {
        std::string key = normal_dependency_name(name);
        if (key.empty())
            return;
        const auto [entry, added] = tiers_.at(tier).emplace(std::move(key), &node);
        if (!added && book_rank(node.book) < book_rank(entry->second->book))
            entry->second = &node;
    }

    /// @brief Packages by normal name, one map per tier.
    std::array<std::map<std::string, const PackageNode *>, kNameTiers> tiers_;
};

/// @brief Maps one declaration.
/// @param declared The declaration.
/// @param index Loaded packages.
/// @param rules Name rules.
/// @return The match.
/// @throws std::bad_alloc If memory runs out.
DependencyMatch match_one(const DeclaredDependency &declared, const PackageIndex &index,
                          const DependencyNameRules &rules)
{
    DependencyMatch match{.declared = declared, .node_id = {}, .base_system = false};
    const PackageNode *node = nullptr;
    if (const std::optional<std::string> page = rules.lookup(declared.kind, declared.name))
    {
        // A rule decides alone: a page that is not loaded leaves the name unmatched.
        if (page->empty())
        {
            match.base_system = true;
            return match;
        }
        node = index.page(*page);
    }
    else
        node = index.find(name_candidates(declared.name));
    if (node == nullptr)
        return match;
    if (book_rank(node->book) == 0)
        match.base_system = true;
    else
        match.node_id = node->node_id;
    return match;
}
} // namespace

DependencyNameRules DependencyNameRules::load(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot read the dependency name rules " + path.string());
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error("Cannot read the dependency name rules " + path.string());
    return parse(text, path.string());
}

DependencyNameRules DependencyNameRules::parse(std::string_view text, std::string_view source_name)
{
    toml::table table;
    try
    {
        table = toml::parse(text, source_name);
    }
    catch (const toml::parse_error &error)
    {
        throw std::runtime_error("Invalid dependency name rules in " + std::string(source_name) +
                                 ": " + std::string(error.description()));
    }
    DependencyNameRules rules;
    for (const auto &[table_name, node] : table)
    {
        const std::optional<DependencyKind> kind = parse_dependency_kind(table_name.str());
        const toml::table *names = node.as_table();
        if (!kind || names == nullptr)
            throw std::runtime_error(std::string(source_name) + ": unknown table [" +
                                     std::string(table_name.str()) +
                                     "]; use [pkg-config], [cmake], [library], [program], or "
                                     "[python]");
        for (const auto &[name, value] : *names)
        {
            const std::optional<std::string> page = value.value<std::string>();
            if (!page)
                throw std::runtime_error(
                    std::string(source_name) + ": [" + std::string(table_name.str()) + "] " +
                    std::string(name.str()) + " must be a page ID in quotes, or \"\"");
            rules.names_[{*kind, normal_dependency_name(name.str())}] = *page;
        }
    }
    return rules;
}

std::optional<std::string> DependencyNameRules::lookup(DependencyKind kind,
                                                       std::string_view name) const
{
    const auto found = names_.find({kind, normal_dependency_name(name)});
    if (found == names_.end())
        return std::nullopt;
    return found->second;
}

std::vector<DependencyMatch>
match_declared_dependencies(const std::vector<DeclaredDependency> &declared,
                            const std::vector<PackageNode> &packages,
                            const DependencyNameRules &rules, std::string_view self_node_id)
{
    const PackageIndex index(packages, self_node_id);
    std::vector<DependencyMatch> matches;
    matches.reserve(declared.size());
    for (const DeclaredDependency &dependency : declared)
        matches.push_back(match_one(dependency, index, rules));
    return matches;
}

} // namespace alfs::core
