#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fnmatch.h>

#include "BookLoaderDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;

namespace
{
using docbook_xml::collect_text_recursive;
using docbook_xml::is_in_admonition;
using docbook_xml::matches_revision;
} // namespace
using namespace detail;

namespace detail
{
bool is_section_element(std::string_view name)
{
    return name.size() == 5 && name.starts_with("sect") && name[4] >= '1' && name[4] <= '9';
}
} // namespace detail

namespace
{
/// @brief Holds a dependency link and the prose that determines its role in the paragraph.
struct DependencyLinkReference
{
    std::string dependency;
    std::string preceding_text;
    bool valid = false;
    bool illustrative = false;
    /// @brief Whether the link is marked `role="runtime"` (post-install).
    bool runtime = false;
};

/// @brief Converts dependency prose to lowercase for case-insensitive matching.
///
/// @param text Prose fragment to normalize.
/// @return Lowercase copy of the input text.
/// @throws None.
std::string lowercase_dependency_text(std::string_view text)
{
    std::string lowercase(text);
    std::ranges::transform(lowercase, lowercase.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    return lowercase;
}

/// @brief Checks whether a character belongs to a dependency prose word.
///
/// @param character Character to classify.
/// @return True for alphanumeric characters and underscores.
/// @throws None.
bool is_dependency_word_character(char character)
{
    const auto unsigned_character = static_cast<unsigned char>(character);
    return std::isalnum(unsigned_character) != 0 || character == '_';
}

/// @brief Finds a case-insensitive prose phrase with word boundaries.
///
/// @param text Text in which to search.
/// @param phrase Lowercase phrase to find.
/// @return True when the phrase appears as a distinct phrase.
/// @throws None.
bool has_dependency_phrase(std::string_view text, std::string_view phrase)
{
    const std::string lowercase = lowercase_dependency_text(text);
    std::size_t position = lowercase.find(phrase);
    while (position != std::string::npos)
    {
        const std::size_t end = position + phrase.size();
        const bool starts_at_word_boundary =
            position == 0 || !is_dependency_word_character(lowercase[position - 1]);
        const bool ends_at_word_boundary =
            end == lowercase.size() || !is_dependency_word_character(lowercase[end]);
        if (starts_at_word_boundary && ends_at_word_boundary)
        {
            return true;
        }
        position = lowercase.find(phrase, position + 1);
    }
    return false;
}

/// @brief Checks whether a lowercase text window starts with a bounded phrase.
///
/// @param text Text window to inspect.
/// @param position Candidate phrase offset.
/// @param phrase Lowercase phrase to match.
/// @return True when the phrase is present with word boundaries.
/// @throws None.
bool matches_dependency_phrase_at(std::string_view text, std::size_t position,
                                  std::string_view phrase)
{
    if (text.substr(position, phrase.size()) != phrase)
    {
        return false;
    }
    const std::size_t end = position + phrase.size();
    return (position == 0 || !is_dependency_word_character(text[position - 1])) &&
           (end == text.size() || !is_dependency_word_character(text[end]));
}

/// @brief Tracks an illustrative clause until its next sentence boundary.
///
/// @param text Newly encountered paragraph prose.
/// @param in_illustrative_clause Current illustrative-clause state.
/// @param trailing_text Short prior suffix for phrases split across XML nodes.
/// @return None.
/// @throws None.
void advance_illustrative_clause(std::string_view text, bool &in_illustrative_clause,
                                 std::string &trailing_text)
{
    const std::string lowercase = lowercase_dependency_text(text);
    std::string scan_text = trailing_text + lowercase;
    static constexpr auto kIllustrativePhrases =
        std::to_array<std::string_view>({"such as", "for example", "e.g."});
    for (std::size_t position = 0; position < scan_text.size(); ++position)
    {
        bool found_phrase = false;
        for (const std::string_view phrase : kIllustrativePhrases)
        {
            if (matches_dependency_phrase_at(scan_text, position, phrase))
            {
                in_illustrative_clause = true;
                position += phrase.size() - 1;
                found_phrase = true;
                break;
            }
        }
        if (!found_phrase && scan_text[position] == '.')
        {
            in_illustrative_clause = false;
        }
    }

    constexpr std::size_t kTrailingTextLength = 16;
    const std::size_t trailing_start =
        scan_text.size() > kTrailingTextLength ? scan_text.size() - kTrailingTextLength : 0;
    trailing_text = scan_text.substr(trailing_start);
}

/// @brief Extracts the dependency name represented by a DocBook external link.
///
/// @param node External link whose linkend or URL should identify a dependency.
/// @return Linkend or URL basename, with query and HTML suffix removed.
/// @throws None.
std::string dependency_from_ulink(const pugi::xml_node &node)
{
    std::string dependency = node.attribute("linkend").as_string();
    if (!dependency.empty())
    {
        return dependency;
    }

    std::string url = node.attribute("url").as_string();
    if (const std::size_t end = url.find_first_of("?#"); end != std::string::npos)
    {
        url.resize(end);
    }
    const std::size_t last = url.find_last_not_of('/');
    if (last == std::string::npos)
    {
        return {};
    }
    const std::size_t start = url.find_last_of('/', last);
    dependency = url.substr(start == std::string::npos ? 0 : start + 1,
                            last - (start == std::string::npos ? 0 : start + 1) + 1);
    if (dependency.ends_with(".html"))
    {
        dependency.resize(dependency.size() - 5);
    }
    return dependency;
}

/// @brief Detects nested package sections that must not contribute parent dependencies.
///
/// @param node XML node whose ancestors are checked.
/// @param dependency_section Current package overview section.
/// @return True when a nested package overview separates the node from the section.
/// @throws None.
bool is_in_nested_package_section(const pugi::xml_node &node,
                                  const pugi::xml_node &dependency_section)
{
    for (pugi::xml_node current = node; current && current != dependency_section;
         current = current.parent())
    {
        if (is_section_element(current.name()) &&
            std::string_view(current.attribute("role").as_string()) == "package")
        {
            return true;
        }
    }
    return false;
}

/// @brief Collects ordered links and prose from one dependency paragraph scope.
///
/// @param node Paragraph or list-item node currently being traversed.
/// @param dependency_section Package overview that bounds extraction.
/// @param init_system Active DocBook revision.
/// @param include_external_links Whether URL links may resolve as dependencies.
/// @param links Ordered destination for the active dependency links.
/// @param preceding_text Prose accumulated since the prior link.
/// @param in_illustrative_clause Current example-clause state.
/// @param trailing_text Prior prose suffix used for split phrases.
/// @return None.
/// @throws None.
void collect_dependency_links(const pugi::xml_node &node, const pugi::xml_node &dependency_section,
                              std::string_view init_system, bool include_external_links,
                              std::vector<DependencyLinkReference> &links,
                              std::string &preceding_text, bool &in_illustrative_clause,
                              std::string &trailing_text)
{
    for (const pugi::xml_node child : node.children())
    {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            preceding_text += child.value();
            advance_illustrative_clause(child.value(), in_illustrative_clause, trailing_text);
            continue;
        }
        if (child.type() != pugi::node_element || !matches_revision(child, init_system) ||
            is_in_admonition(child, dependency_section) ||
            is_in_nested_package_section(child, dependency_section))
        {
            continue;
        }

        const std::string_view name = child.name();
        if (name == "para" || name == "itemizedlist")
        {
            continue;
        }
        if (name == "xref" || name == "ulink")
        {
            const bool is_xref = name == "xref";
            const bool nodep = std::string_view(child.attribute("role").as_string()) == "nodep";
            DependencyLinkReference reference;
            reference.preceding_text = preceding_text;
            reference.illustrative = in_illustrative_clause;
            reference.runtime = std::string_view(child.attribute("role").as_string()) == "runtime";
            if (is_xref)
            {
                reference.dependency = child.attribute("linkend").as_string();
                const std::string lowercase_preceding = lowercase_dependency_text(preceding_text);
                const std::size_t last = lowercase_preceding.find_last_not_of(" \t\r\n");
                const bool explanatory =
                    last != std::string::npos && std::string_view(lowercase_preceding)
                                                     .substr(0, last + 1)
                                                     .ends_with("required for");
                reference.valid = !nodep && !explanatory && !reference.dependency.empty();
            }
            else
            {
                reference.dependency = dependency_from_ulink(child);
                reference.valid = include_external_links && !nodep && !reference.dependency.empty();
            }
            links.push_back(std::move(reference));
            preceding_text.clear();
            trailing_text.clear();
            continue;
        }

        collect_dependency_links(child, dependency_section, init_system, include_external_links,
                                 links, preceding_text, in_illustrative_clause, trailing_text);
    }
}

/// @brief Removes balanced parenthetical asides from separator prose.
///
/// @details A note such as “(needed for http, https, ftp or ftps)” describes
/// the preceding link; its words do not join that link to the next one. An
/// unbalanced parenthesis, as in “(or”, is kept, because it opens a clause
/// that does continue into the next link.
/// @param text Prose between consecutive dependency links.
/// @return The prose with every closed parenthesized span removed.
/// @throws None.
std::string strip_parenthetical_asides(std::string_view text)
{
    std::string result;
    std::vector<std::size_t> open_positions;
    for (const char character : text)
    {
        if (character == '(')
        {
            open_positions.push_back(result.size());
        }
        else if (character == ')' && !open_positions.empty())
        {
            result.resize(open_positions.back());
            open_positions.pop_back();
            result += ' ';
            continue;
        }
        result += character;
    }
    return result;
}

/// @brief Checks whether a separator connects alternative dependency choices.
///
/// @param text Prose between consecutive dependency links.
/// @return True when the separator, outside parenthetical asides, contains
///         “or” or “and/or”.
/// @throws None.
bool is_disjunctive_dependency_separator(std::string_view text)
{
    const std::string separator = strip_parenthetical_asides(text);
    return has_dependency_phrase(separator, "or") || has_dependency_phrase(separator, "and/or");
}

/// @brief Checks whether a separator contains only commas and whitespace.
///
/// @param text Prose between consecutive dependency links.
/// @return True when the fragment is a comma-list separator.
/// @throws None.
bool is_comma_dependency_separator(std::string_view text)
{
    bool found_comma = false;
    for (const unsigned char character : text)
    {
        if (character == ',')
        {
            found_comma = true;
        }
        else if (std::isspace(character) == 0)
        {
            return false;
        }
    }
    return found_comma;
}

/// @brief Extracts dependencies from an eligible paragraph or one list item.
///
/// @param scope Dependency paragraph or list item being evaluated independently.
/// @param dependency_section Package overview section limiting the search.
/// @param role Required, recommended, or optional dependency classification.
/// @param init_system Active DocBook revision.
/// @param include_external_links Whether URL links may resolve as dependencies.
/// @param dependencies Destination dependency list.
/// @param runtime_only Select only `role="runtime"` links instead of build-time links.
/// @return None.
/// @throws None.
void extract_dependency_scope(const pugi::xml_node &scope, const pugi::xml_node &dependency_section,
                              std::string_view role, std::string_view init_system,
                              bool include_external_links, std::vector<std::string> &dependencies,
                              bool runtime_only);

/// @brief Processes nested paragraphs and list items without merging their prose.
///
/// @param node Container whose eligible descendants are visited.
/// @param dependency_section Package overview section limiting the search.
/// @param role Required, recommended, or optional dependency classification.
/// @param init_system Active DocBook revision.
/// @param include_external_links Whether URL links may resolve as dependencies.
/// @param dependencies Destination dependency list.
/// @param runtime_only Select only `role="runtime"` links instead of build-time links.
/// @return None.
/// @throws None.
void extract_nested_dependency_scopes(const pugi::xml_node &node,
                                      const pugi::xml_node &dependency_section,
                                      std::string_view role, std::string_view init_system,
                                      bool include_external_links,
                                      std::vector<std::string> &dependencies, bool runtime_only)
{
    for (const pugi::xml_node child : node.children())
    {
        if (child.type() != pugi::node_element || !matches_revision(child, init_system) ||
            is_in_admonition(child, dependency_section) ||
            is_in_nested_package_section(child, dependency_section))
        {
            continue;
        }

        const std::string_view name = child.name();
        if (name == "para")
        {
            const std::string_view nested_role = child.attribute("role").as_string();
            if (nested_role.empty() || nested_role == role)
            {
                extract_dependency_scope(child, dependency_section, role, init_system,
                                         include_external_links, dependencies, runtime_only);
            }
            continue;
        }
        if (name == "itemizedlist")
        {
            for (const pugi::xml_node list_item : child.children("listitem"))
            {
                if (matches_revision(list_item, init_system) &&
                    !is_in_admonition(list_item, dependency_section) &&
                    !is_in_nested_package_section(list_item, dependency_section))
                {
                    extract_dependency_scope(list_item, dependency_section, role, init_system,
                                             include_external_links, dependencies, runtime_only);
                }
            }
            continue;
        }
        extract_nested_dependency_scopes(child, dependency_section, role, init_system,
                                         include_external_links, dependencies, runtime_only);
    }
}

/// @brief Selects the first valid alternative and preserves conjunctive links.
///
/// @param scope Dependency paragraph or list item being evaluated independently.
/// @param dependency_section Package overview section limiting the search.
/// @param role Required, recommended, or optional dependency classification.
/// @param init_system Active DocBook revision.
/// @param include_external_links Whether URL links may resolve as dependencies.
/// @param dependencies Destination dependency list.
/// @param runtime_only Select only `role="runtime"` links instead of build-time links.
/// @return None.
/// @throws None.
void extract_dependency_scope(const pugi::xml_node &scope, const pugi::xml_node &dependency_section,
                              std::string_view role, std::string_view init_system,
                              bool include_external_links, std::vector<std::string> &dependencies,
                              bool runtime_only)
{
    std::vector<DependencyLinkReference> links;
    std::string preceding_text;
    std::string trailing_text;
    bool in_illustrative_clause = false;
    collect_dependency_links(scope, dependency_section, init_system, include_external_links, links,
                             preceding_text, in_illustrative_clause, trailing_text);

    std::vector<bool> alternative_edges(links.size(), false);
    const bool leading_alternative_cue =
        !links.empty() && (has_dependency_phrase(links.front().preceding_text, "either") ||
                           has_dependency_phrase(links.front().preceding_text, "at least one of"));
    for (std::size_t index = 1; index < links.size(); ++index)
    {
        if (!is_disjunctive_dependency_separator(links[index].preceding_text))
        {
            continue;
        }

        std::size_t group_start = index - 1;
        while (group_start > 0 && is_comma_dependency_separator(links[group_start].preceding_text))
        {
            --group_start;
        }
        if (group_start < index - 1 || leading_alternative_cue)
        {
            for (std::size_t edge = group_start + 1; edge <= index; ++edge)
            {
                alternative_edges[edge] = true;
            }
        }
        else
        {
            alternative_edges[index] = true;
        }
    }

    std::size_t index = 0;
    while (index < links.size())
    {
        std::size_t group_end = index;
        while (group_end + 1 < links.size() && alternative_edges[group_end + 1])
        {
            ++group_end;
        }
        if (group_end > index)
        {
            for (std::size_t alternative = index; alternative <= group_end; ++alternative)
            {
                if (links[alternative].valid && !links[alternative].illustrative &&
                    links[alternative].runtime == runtime_only)
                {
                    dependencies.push_back(links[alternative].dependency);
                    break;
                }
            }
        }
        else if (links[index].valid && !links[index].illustrative &&
                 links[index].runtime == runtime_only)
        {
            dependencies.push_back(links[index].dependency);
        }
        index = group_end + 1;
    }

    extract_nested_dependency_scopes(scope, dependency_section, role, init_system,
                                     include_external_links, dependencies, runtime_only);
}
} // namespace

namespace detail
{
std::vector<std::string> extract_dep_links(const pugi::xml_node &dependency_section,
                                           std::string_view role, std::string_view init_system,
                                           bool include_external_links, bool runtime_only)
{
    std::vector<std::string> dependencies;
    const std::string xpath = ".//para[@role='" + std::string(role) + "']";
    for (const pugi::xpath_node &xpath_node : dependency_section.select_nodes(xpath.c_str()))
    {
        const pugi::xml_node paragraph = xpath_node.node();
        if (!matches_revision(paragraph, init_system) ||
            is_in_admonition(paragraph, dependency_section) ||
            is_in_nested_package_section(paragraph, dependency_section))
        {
            continue;
        }

        bool has_same_role_ancestor = false;
        for (pugi::xml_node ancestor = paragraph.parent();
             ancestor && ancestor != dependency_section; ancestor = ancestor.parent())
        {
            if (std::string_view(ancestor.name()) == "para" &&
                std::string_view(ancestor.attribute("role").as_string()) == role)
            {
                has_same_role_ancestor = true;
                break;
            }
        }
        if (!has_same_role_ancestor)
        {
            extract_dependency_scope(paragraph, dependency_section, role, init_system,
                                     include_external_links, dependencies, runtime_only);
        }
    }
    return dependencies;
}

std::vector<std::string> extract_dependency_section_links(const pugi::xml_node &pkg_sect,
                                                          std::string_view init_system)
{
    std::vector<std::string> dependencies;
    for (const pugi::xml_node heading : pkg_sect.children("bridgehead"))
    {
        std::string title;
        collect_text_recursive(heading, init_system, title);
        std::ranges::transform(title, title.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::tolower(ch)); });
        if (title.find("dependencies") == std::string::npos)
            continue;

        for (pugi::xml_node sibling = heading.next_sibling(); sibling;
             sibling = sibling.next_sibling())
        {
            if (sibling.type() == pugi::node_element &&
                std::string_view(sibling.name()) == "bridgehead")
                break;
            // A `role="nodump"` paragraph is for the reader only (e.g. a
            // kernel-configuration link listed as a runtime dependency).
            if (!matches_revision(sibling, init_system) || is_in_admonition(sibling, pkg_sect) ||
                std::string_view(sibling.attribute("role").as_string()) == "nodump")
                continue;

            for (const pugi::xpath_node xnode : sibling.select_nodes(".//xref"))
            {
                if (!matches_revision(xnode.node(), init_system) ||
                    is_in_admonition(xnode.node(), pkg_sect) ||
                    std::string_view(xnode.node().attribute("role").as_string()) == "nodep")
                    continue;
                const std::string linkend = xnode.node().attribute("linkend").as_string();
                if (!linkend.empty())
                    dependencies.push_back(linkend);
            }
        }
    }
    return dependencies;
}
} // namespace detail

} // namespace alfs::parser
