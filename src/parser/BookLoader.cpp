#include "alfs/parser/BookLoader.hpp"
#include <toml++/toml.hpp>
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include <pugixml.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <fnmatch.h>

namespace alfs::parser
{
    using namespace alfs::core;

    namespace
    {
        using DocBookXml::matches_revision;
        using DocBookXml::is_admonition_element;
        using DocBookXml::is_in_admonition;
        using DocBookXml::collect_text_recursive;
        using DocBookXml::expand_installation_xincludes;
        using BookArtifactHelpers::normalize_name;
        using BookArtifactHelpers::trim_text;

        bool is_section_element(std::string_view name)
        {
            return name.size() == 5 && name.starts_with("sect") &&
                   name[4] >= '1' && name[4] <= '9';
        }

        CommandRole map_remap_to_role(std::string_view remap)
        {
            if (remap == "test")
                return CommandRole::Test;
            if (remap == "install")
                return CommandRole::Install;
            if (remap == "configure")
                return CommandRole::Configure;
            return CommandRole::Build;
        }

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
            std::transform(
                lowercase.begin(), lowercase.end(), lowercase.begin(),
                [](unsigned char character)
                {
                    return static_cast<char>(std::tolower(character));
                });
            return lowercase;
        }

        /// @brief Checks whether a character belongs to a dependency prose word.
        ///
        /// @param character Character to classify.
        /// @return True for alphanumeric characters and underscores.
        /// @throws None.
        bool is_dependency_word_character(char character)
        {
            const auto unsigned_character =
                static_cast<unsigned char>(character);
            return std::isalnum(unsigned_character) != 0 || character == '_';
        }

        /// @brief Finds a case-insensitive prose phrase with word boundaries.
        ///
        /// @param text Text in which to search.
        /// @param phrase Lowercase phrase to find.
        /// @return True when the phrase appears as a distinct phrase.
        /// @throws None.
        bool has_dependency_phrase(
            std::string_view text,
            std::string_view phrase)
        {
            const std::string lowercase = lowercase_dependency_text(text);
            std::size_t position = lowercase.find(phrase);
            while (position != std::string::npos)
            {
                const std::size_t end = position + phrase.size();
                const bool starts_at_word_boundary =
                    position == 0 ||
                    !is_dependency_word_character(lowercase[position - 1]);
                const bool ends_at_word_boundary =
                    end == lowercase.size() ||
                    !is_dependency_word_character(lowercase[end]);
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
        bool matches_dependency_phrase_at(
            std::string_view text,
            std::size_t position,
            std::string_view phrase)
        {
            if (text.substr(position, phrase.size()) != phrase)
            {
                return false;
            }
            const std::size_t end = position + phrase.size();
            return (position == 0 ||
                    !is_dependency_word_character(text[position - 1])) &&
                   (end == text.size() ||
                    !is_dependency_word_character(text[end]));
        }

        /// @brief Tracks an illustrative clause until its next sentence boundary.
        ///
        /// @param text Newly encountered paragraph prose.
        /// @param in_illustrative_clause Current illustrative-clause state.
        /// @param trailing_text Short prior suffix for phrases split across XML nodes.
        /// @return None.
        /// @throws None.
        void advance_illustrative_clause(
            std::string_view text,
            bool &in_illustrative_clause,
            std::string &trailing_text)
        {
            std::string lowercase = lowercase_dependency_text(text);
            std::string scan_text = trailing_text + lowercase;
            static constexpr std::string_view kIllustrativePhrases[] = {
                "such as", "for example", "e.g."};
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
                scan_text.size() > kTrailingTextLength
                    ? scan_text.size() - kTrailingTextLength
                    : 0;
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
            if (const std::size_t end = url.find_first_of("?#");
                end != std::string::npos)
            {
                url.resize(end);
            }
            const std::size_t last = url.find_last_not_of('/');
            if (last == std::string::npos)
            {
                return {};
            }
            const std::size_t start = url.find_last_of('/', last);
            dependency = url.substr(
                start == std::string::npos ? 0 : start + 1,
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
        bool is_in_nested_package_section(
            const pugi::xml_node &node,
            const pugi::xml_node &dependency_section)
        {
            for (pugi::xml_node current = node;
                 current && current != dependency_section;
                 current = current.parent())
            {
                if (is_section_element(current.name()) &&
                    std::string_view(current.attribute("role").as_string()) ==
                        "package")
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
        void collect_dependency_links(
            const pugi::xml_node &node,
            const pugi::xml_node &dependency_section,
            std::string_view init_system,
            bool include_external_links,
            std::vector<DependencyLinkReference> &links,
            std::string &preceding_text,
            bool &in_illustrative_clause,
            std::string &trailing_text)
        {
            for (pugi::xml_node child : node.children())
            {
                if (child.type() == pugi::node_pcdata ||
                    child.type() == pugi::node_cdata)
                {
                    preceding_text += child.value();
                    advance_illustrative_clause(
                        child.value(), in_illustrative_clause, trailing_text);
                    continue;
                }
                if (child.type() != pugi::node_element ||
                    !matches_revision(child, init_system) ||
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
                    const bool nodep =
                        std::string_view(child.attribute("role").as_string()) ==
                        "nodep";
                    DependencyLinkReference reference;
                    reference.preceding_text = preceding_text;
                    reference.illustrative = in_illustrative_clause;
                    reference.runtime =
                        std::string_view(child.attribute("role").as_string()) ==
                        "runtime";
                    if (is_xref)
                    {
                        reference.dependency =
                            child.attribute("linkend").as_string();
                        const std::string lowercase_preceding =
                            lowercase_dependency_text(preceding_text);
                        const std::size_t last =
                            lowercase_preceding.find_last_not_of(" \t\r\n");
                        const bool explanatory =
                            last != std::string::npos &&
                            std::string_view(lowercase_preceding).substr(0, last + 1)
                                .ends_with("required for");
                        reference.valid =
                            !nodep && !explanatory &&
                            !reference.dependency.empty();
                    }
                    else
                    {
                        reference.dependency = dependency_from_ulink(child);
                        reference.valid =
                            include_external_links && !nodep &&
                            !reference.dependency.empty();
                    }
                    links.push_back(std::move(reference));
                    preceding_text.clear();
                    trailing_text.clear();
                    continue;
                }

                collect_dependency_links(
                    child, dependency_section, init_system,
                    include_external_links, links, preceding_text,
                    in_illustrative_clause, trailing_text);
            }
        }

        /// @brief Checks whether a separator connects alternative dependency choices.
        ///
        /// @param text Prose between consecutive dependency links.
        /// @return True when the separator contains “or” or “and/or”.
        /// @throws None.
        bool is_disjunctive_dependency_separator(std::string_view text)
        {
            return has_dependency_phrase(text, "or") ||
                   has_dependency_phrase(text, "and/or");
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
        void extract_dependency_scope(
            const pugi::xml_node &scope,
            const pugi::xml_node &dependency_section,
            std::string_view role,
            std::string_view init_system,
            bool include_external_links,
            std::vector<std::string> &dependencies,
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
        void extract_nested_dependency_scopes(
            const pugi::xml_node &node,
            const pugi::xml_node &dependency_section,
            std::string_view role,
            std::string_view init_system,
            bool include_external_links,
            std::vector<std::string> &dependencies,
            bool runtime_only)
        {
            for (pugi::xml_node child : node.children())
            {
                if (child.type() != pugi::node_element ||
                    !matches_revision(child, init_system) ||
                    is_in_admonition(child, dependency_section) ||
                    is_in_nested_package_section(child, dependency_section))
                {
                    continue;
                }

                const std::string_view name = child.name();
                if (name == "para")
                {
                    const std::string_view nested_role =
                        child.attribute("role").as_string();
                    if (nested_role.empty() || nested_role == role)
                    {
                        extract_dependency_scope(
                            child, dependency_section, role, init_system,
                            include_external_links, dependencies, runtime_only);
                    }
                    continue;
                }
                if (name == "itemizedlist")
                {
                    for (pugi::xml_node list_item : child.children("listitem"))
                    {
                        if (matches_revision(list_item, init_system) &&
                            !is_in_admonition(list_item, dependency_section) &&
                            !is_in_nested_package_section(
                                list_item, dependency_section))
                        {
                            extract_dependency_scope(
                                list_item, dependency_section, role,
                                init_system, include_external_links,
                                dependencies, runtime_only);
                        }
                    }
                    continue;
                }
                extract_nested_dependency_scopes(
                    child, dependency_section, role, init_system,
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
        void extract_dependency_scope(
            const pugi::xml_node &scope,
            const pugi::xml_node &dependency_section,
            std::string_view role,
            std::string_view init_system,
            bool include_external_links,
            std::vector<std::string> &dependencies,
            bool runtime_only)
        {
            std::vector<DependencyLinkReference> links;
            std::string preceding_text;
            std::string trailing_text;
            bool in_illustrative_clause = false;
            collect_dependency_links(
                scope, dependency_section, init_system, include_external_links,
                links, preceding_text, in_illustrative_clause, trailing_text);

            std::vector<bool> alternative_edges(links.size(), false);
            const bool leading_alternative_cue =
                !links.empty() &&
                (has_dependency_phrase(links.front().preceding_text, "either") ||
                 has_dependency_phrase(
                     links.front().preceding_text, "at least one of"));
            for (std::size_t index = 1; index < links.size(); ++index)
            {
                if (!is_disjunctive_dependency_separator(
                        links[index].preceding_text))
                {
                    continue;
                }

                std::size_t group_start = index - 1;
                while (group_start > 0 &&
                       is_comma_dependency_separator(
                           links[group_start].preceding_text))
                {
                    --group_start;
                }
                if (group_start < index - 1 || leading_alternative_cue)
                {
                    for (std::size_t edge = group_start + 1;
                         edge <= index;
                         ++edge)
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
                while (group_end + 1 < links.size() &&
                       alternative_edges[group_end + 1])
                {
                    ++group_end;
                }
                if (group_end > index)
                {
                    for (std::size_t alternative = index;
                         alternative <= group_end;
                         ++alternative)
                    {
                        if (links[alternative].valid &&
                            !links[alternative].illustrative &&
                            links[alternative].runtime == runtime_only)
                        {
                            dependencies.push_back(
                                links[alternative].dependency);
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

            extract_nested_dependency_scopes(
                scope, dependency_section, role, init_system,
                include_external_links, dependencies, runtime_only);
        }

        /// @brief Extracts dependencies from role-tagged package-overview paragraphs.
        ///
        /// @param dependency_section Package overview section containing dependencies.
        /// @param role Required, recommended, or optional dependency classification.
        /// @param init_system Active DocBook revision.
        /// @param include_external_links Whether URL links may resolve as dependencies.
        /// @param runtime_only Return only `role="runtime"` (post-install) links;
        ///        otherwise those links are excluded.
        /// @return Dependencies selected from active, non-admonition paragraphs.
        /// @throws None.
        std::vector<std::string> extract_dep_links(
            const pugi::xml_node &dependency_section,
            std::string_view role,
            std::string_view init_system,
            bool include_external_links,
            bool runtime_only = false)
        {
            std::vector<std::string> dependencies;
            const std::string xpath =
                ".//para[@role='" + std::string(role) + "']";
            for (const pugi::xpath_node &xpath_node :
                 dependency_section.select_nodes(xpath.c_str()))
            {
                const pugi::xml_node paragraph = xpath_node.node();
                if (!matches_revision(paragraph, init_system) ||
                    is_in_admonition(paragraph, dependency_section) ||
                    is_in_nested_package_section(
                        paragraph, dependency_section))
                {
                    continue;
                }

                bool has_same_role_ancestor = false;
                for (pugi::xml_node ancestor = paragraph.parent();
                     ancestor && ancestor != dependency_section;
                     ancestor = ancestor.parent())
                {
                    if (std::string_view(ancestor.name()) == "para" &&
                        std::string_view(ancestor.attribute("role").as_string()) ==
                            role)
                    {
                        has_same_role_ancestor = true;
                        break;
                    }
                }
                if (!has_same_role_ancestor)
                {
                    extract_dependency_scope(
                        paragraph, dependency_section, role, init_system,
                        include_external_links, dependencies, runtime_only);
                }
            }
            return dependencies;
        }

        /// @brief Collects section references from explicit dependency bridgeheads.
        ///
        /// @param pkg_sect Package overview containing dependency headings.
        /// @param init_system Active DocBook revision.
        /// @return Active section identifiers, excluding references marked nodep.
        /// @throws None.
        std::vector<std::string> extract_dependency_section_links(
            const pugi::xml_node &pkg_sect,
            std::string_view init_system)
        {
            std::vector<std::string> dependencies;
            for (pugi::xml_node heading : pkg_sect.children("bridgehead"))
            {
                std::string title;
                collect_text_recursive(heading, init_system, title);
                std::transform(title.begin(), title.end(), title.begin(),
                               [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (title.find("dependencies") == std::string::npos)
                    continue;

                for (pugi::xml_node sibling = heading.next_sibling(); sibling;
                     sibling = sibling.next_sibling())
                {
                    if (sibling.type() == pugi::node_element &&
                        std::string_view(sibling.name()) == "bridgehead")
                        break;
                    if (!matches_revision(sibling, init_system) || is_in_admonition(sibling, pkg_sect))
                        continue;

                    for (pugi::xpath_node xnode : sibling.select_nodes(".//xref"))
                    {
                        if (!matches_revision(xnode.node(), init_system) ||
                            is_in_admonition(xnode.node(), pkg_sect) ||
                            std::string_view(
                                xnode.node().attribute("role").as_string()) ==
                                "nodep")
                            continue;
                        const std::string linkend = xnode.node().attribute("linkend").as_string();
                        if (!linkend.empty())
                            dependencies.push_back(linkend);
                    }
                }
            }
            return dependencies;
        }

        /// @brief Extracts download artifacts while keeping each checksum with its own item.
        ///
        /// Checksums in the URL paragraph or another paragraph of the same list item
        /// take precedence; following checksum-only list items are considered only
        /// until the next active download entry.
        ///
        /// @param pkg_sect Package information section containing download lists.
        /// @param init_system Init-system revision used to filter XML content.
        /// @return Download artifacts with their matching checksums when available.
        /// @throws std::regex_error If a checksum expression cannot be compiled.
        std::vector<SourceArtifact> extract_artifacts(
            const pugi::xml_node &pkg_sect,
            std::string_view init_system)
        {
            static const std::regex sha256_expression(
                R"(SHA256\s+sum:\s*([a-fA-F0-9]{64}))",
                std::regex::icase);
            static const std::regex md5_expression(
                R"(MD5\s+sum:\s*([a-fA-F0-9]{32}))",
                std::regex::icase);
            std::vector<SourceArtifact> artifacts;
            for (pugi::xpath_node item_match :
                 pkg_sect.select_nodes(".//itemizedlist/listitem"))
            {
                const pugi::xml_node download_item = item_match.node();
                if (!matches_revision(download_item, init_system) ||
                    is_in_admonition(download_item, pkg_sect))
                {
                    continue;
                }

                for (pugi::xpath_node para_match :
                     download_item.select_nodes("./para"))
                {
                    const pugi::xml_node para = para_match.node();
                    if (!matches_revision(para, init_system) ||
                        is_in_admonition(para, pkg_sect))
                    {
                        continue;
                    }

                    const pugi::xml_node ulink = para.child("ulink");
                    if (!ulink || !matches_revision(ulink, init_system) ||
                        is_in_admonition(ulink, pkg_sect))
                    {
                        continue;
                    }

                    SourceArtifact artifact;
                    artifact.url = trim_text(ulink.attribute("url").as_string());
                    if (artifact.url.empty() || artifact.url.ends_with('/'))
                    {
                        continue;
                    }
                    // Links to other book pages (e.g. GLFS' "BLFS Equivalent
                    // Packages" list) are references, not downloads.
                    {
                        std::string lowered = artifact.url;
                        if (const std::size_t query = lowered.find_first_of("?#");
                            query != std::string::npos)
                            lowered.resize(query);
                        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                                       [](unsigned char character)
                                       { return static_cast<char>(std::tolower(character)); });
                        if (lowered.ends_with(".html") || lowered.ends_with(".htm") ||
                            lowered.ends_with(".php"))
                            continue;
                    }

                    if (const std::size_t slash = artifact.url.find_last_of('/');
                        slash != std::string::npos)
                    {
                        artifact.filename = artifact.url.substr(slash + 1);
                    }
                    artifact.is_patch =
                        artifact.filename.find(".patch") != std::string::npos;

                    const auto attach_checksum = [&](std::string_view text)
                    {
                        const std::string owned_text(text);
                        std::smatch match;
                        if (std::regex_search(
                                owned_text, match, sha256_expression))
                        {
                            artifact.hash_algo = "sha256";
                            artifact.checksum = match[1].str();
                            return true;
                        }
                        if (std::regex_search(
                                owned_text, match, md5_expression))
                        {
                            artifact.hash_algo = "md5";
                            artifact.checksum = match[1].str();
                            return true;
                        }
                        return false;
                    };

                    std::string full_para;
                    collect_text_recursive(para, init_system, full_para, true);
                    bool checksum_found = attach_checksum(full_para);
                    if (!checksum_found)
                    {
                        for (pugi::xml_node sibling_para :
                             download_item.children("para"))
                        {
                            if (sibling_para == para ||
                                !matches_revision(sibling_para, init_system) ||
                                is_in_admonition(sibling_para, pkg_sect))
                            {
                                continue;
                            }
                            std::string sibling_para_text;
                            collect_text_recursive(
                                sibling_para, init_system, sibling_para_text, true);
                            if (attach_checksum(sibling_para_text))
                            {
                                checksum_found = true;
                                break;
                            }
                        }
                    }

                    if (!checksum_found)
                    {
                        const pugi::xml_node itemizedlist = download_item.parent();
                        bool passed_download_item = false;
                        for (pugi::xml_node sibling :
                             itemizedlist.children("listitem"))
                        {
                            if (sibling == download_item)
                            {
                                passed_download_item = true;
                                continue;
                            }
                            if (!passed_download_item ||
                                !matches_revision(sibling, init_system) ||
                                is_in_admonition(sibling, pkg_sect))
                            {
                                continue;
                            }

                            bool contains_download_link = false;
                            for (pugi::xpath_node sibling_link_match :
                                 sibling.select_nodes(".//ulink"))
                            {
                                const pugi::xml_node sibling_link =
                                    sibling_link_match.node();
                                if (!matches_revision(sibling_link, init_system) ||
                                    is_in_admonition(sibling_link, pkg_sect))
                                {
                                    continue;
                                }
                                const std::string sibling_url =
                                    trim_text(sibling_link.attribute("url").as_string());
                                if (!sibling_url.empty() &&
                                    !sibling_url.ends_with('/'))
                                {
                                    contains_download_link = true;
                                    break;
                                }
                            }
                            if (contains_download_link)
                            {
                                break;
                            }

                            std::string sibling_text;
                            collect_text_recursive(
                                sibling, init_system, sibling_text, true);
                            if (attach_checksum(sibling_text))
                            {
                                break;
                            }
                        }
                    }

                    artifacts.push_back(std::move(artifact));
                }
            }
            return artifacts;
        }

        /// @brief Parses an SBU quantity, using the upper bound for ranges.
        ///
        /// @param text Text containing an SBU value.
        /// @return Parsed SBU quantity, or no value when no valid SBU figure exists.
        /// @throws None.
        std::optional<double> parse_sbu_value(std::string_view text)
        {
            static const std::regex sbu_expression(
                R"((?:less\s+than|about|approx(?:imately)?\.?|approximately)?\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+)(?:\s*(?:-|to)\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+))?\s*SBU)",
                std::regex::icase);
            // The expression needs a literal "SBU" (any case); skip the regex otherwise.
            const auto sbu = std::search(
                text.begin(), text.end(), std::begin("SBU"), std::prev(std::end("SBU")),
                [](char left, char right)
                {
                    return std::toupper(static_cast<unsigned char>(left)) == right;
                });
            if (sbu == text.end())
            {
                return std::nullopt;
            }
            const std::string owned_text(text);
            std::smatch match;
            if (!std::regex_search(owned_text, match, sbu_expression))
            {
                return std::nullopt;
            }

            const std::string &selected_bound =
                match[2].matched ? match[2].str() : match[1].str();
            double value = 0.0;
            const char *begin = selected_bound.data();
            const char *end = begin + selected_bound.size();
            const auto result = std::from_chars(
                begin, end, value, std::chars_format::general);
            if (result.ec != std::errc{} || result.ptr != end)
            {
                return std::nullopt;
            }
            return value;
        }

        /// @brief Extracts an estimated SBU from segmented lists, tables, or prose.
        ///
        /// Ranges use their upper bound, and "less than N SBU" uses N as a
        /// conservative estimate. Admonitions and revision-inactive content are ignored.
        ///
        /// @param package_info Package information section or containing book section.
        /// @param init_system Active init-system revision.
        /// @return Estimated SBU, or 0.0 if no SBU figure is present.
        /// @throws None.
        double extract_estimated_sbu(
            const pugi::xml_node &package_info,
            std::string_view init_system)
        {
            const auto lowercase = [](std::string text)
            {
                std::transform(
                    text.begin(), text.end(), text.begin(),
                    [](unsigned char character)
                    {
                        return static_cast<char>(std::tolower(character));
                    });
                return text;
            };
            const auto read_text = [init_system](const pugi::xml_node &element)
            {
                std::string text;
                collect_text_recursive(element, init_system, text, true);
                return trim_text(std::move(text));
            };

            for (pugi::xpath_node list_match :
                 package_info.select_nodes(".//segmentedlist"))
            {
                const pugi::xml_node list = list_match.node();
                if (!matches_revision(list, init_system) ||
                    is_in_admonition(list, package_info))
                {
                    continue;
                }

                std::size_t estimated_index = 0;
                bool found_estimated_title = false;
                for (pugi::xml_node title : list.children("segtitle"))
                {
                    const std::string title_text = lowercase(read_text(title));
                    if (title_text.find("estimated build time") != std::string::npos ||
                        title_text.find("build time") != std::string::npos)
                    {
                        found_estimated_title = true;
                        break;
                    }
                    ++estimated_index;
                }
                if (!found_estimated_title)
                {
                    continue;
                }

                for (pugi::xml_node item : list.children("seglistitem"))
                {
                    if (!matches_revision(item, init_system) ||
                        is_in_admonition(item, package_info))
                    {
                        continue;
                    }
                    std::size_t segment_index = 0;
                    for (pugi::xml_node segment : item.children("seg"))
                    {
                        if (segment_index++ != estimated_index)
                        {
                            continue;
                        }
                        if (const auto estimate = parse_sbu_value(read_text(segment)))
                        {
                            return *estimate;
                        }
                        break;
                    }
                }
            }

            for (pugi::xpath_node table_match :
                 package_info.select_nodes(".//table | .//informaltable"))
            {
                const pugi::xml_node table = table_match.node();
                if (!matches_revision(table, init_system) ||
                    is_in_admonition(table, package_info))
                {
                    continue;
                }

                std::optional<std::size_t> estimated_column;
                for (pugi::xpath_node row_match :
                     table.select_nodes(".//row | .//tr"))
                {
                    const pugi::xml_node row = row_match.node();
                    if (!matches_revision(row, init_system) ||
                        is_in_admonition(row, package_info))
                    {
                        continue;
                    }

                    std::vector<std::string> cells;
                    for (pugi::xpath_node cell_match :
                         row.select_nodes("./entry | ./td | ./th"))
                    {
                        const pugi::xml_node cell = cell_match.node();
                        if (matches_revision(cell, init_system) &&
                            !is_in_admonition(cell, package_info))
                        {
                            cells.push_back(read_text(cell));
                        }
                    }

                    bool found_estimated_label = false;
                    for (std::size_t index = 0; index < cells.size(); ++index)
                    {
                        const std::string cell_text = lowercase(cells[index]);
                        if (cell_text.find("estimated build time") != std::string::npos ||
                            cell_text.find("build time") != std::string::npos)
                        {
                            found_estimated_label = true;
                            estimated_column = index;
                            break;
                        }
                    }
                    if (found_estimated_label)
                    {
                        for (const std::string &cell : cells)
                        {
                            if (const auto estimate = parse_sbu_value(cell))
                            {
                                return *estimate;
                            }
                        }
                    }
                    else if (estimated_column && *estimated_column < cells.size())
                    {
                        if (const auto estimate =
                                parse_sbu_value(cells[*estimated_column]))
                        {
                            return *estimate;
                        }
                    }
                }
            }

            const auto paragraphs = package_info.select_nodes(".//para");
            for (const pugi::xpath_node paragraph_match : paragraphs)
            {
                const pugi::xml_node paragraph = paragraph_match.node();
                if (!matches_revision(paragraph, init_system) ||
                    is_in_admonition(paragraph, package_info))
                {
                    continue;
                }
                const std::string paragraph_text = read_text(paragraph);
                const std::string normalized_text = lowercase(paragraph_text);
                const auto estimate = parse_sbu_value(paragraph_text);
                if (!estimate)
                {
                    continue;
                }
                if (normalized_text.find("estimated") != std::string::npos ||
                    normalized_text.find("build time") != std::string::npos)
                {
                    return *estimate;
                }
            }
            for (const pugi::xpath_node paragraph_match : paragraphs)
            {
                const pugi::xml_node paragraph = paragraph_match.node();
                if (!matches_revision(paragraph, init_system) ||
                    is_in_admonition(paragraph, package_info))
                {
                    continue;
                }
                if (const auto estimate = parse_sbu_value(read_text(paragraph)))
                {
                    return *estimate;
                }
            }
            return 0.0;
        }

        /// @brief Parses a disk-space quantity and converts it to megabytes.
        ///
        /// Ranges use the upper bound. KB and KiB are converted using 1024 units
        /// per megabyte, and GB and GiB using 1024 megabytes per unit.
        ///
        /// @param text Text containing a disk-space amount and unit.
        /// @return Parsed megabyte quantity, or no value when no valid quantity exists.
        /// @throws None.
        std::optional<double> parse_disk_space_value(std::string_view text)
        {
            static const std::regex disk_expression(
                R"((?:less\s+than|about|approx(?:imately)?\.?|approximately|<)?\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+)\s*(KiB|KB|MiB|MB|GiB|GB)?(?:\s*(?:-|to)\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+)\s*(KiB|KB|MiB|MB|GiB|GB)?)?\b)",
                std::regex::icase);
            const std::string owned_text(text);
            std::smatch match;
            if (!std::regex_search(owned_text, match, disk_expression))
            {
                return std::nullopt;
            }

            const auto parse_number = [](const std::string &number)
                -> std::optional<double>
            {
                double value = 0.0;
                const char *begin = number.data();
                const char *end = begin + number.size();
                const auto result = std::from_chars(
                    begin, end, value, std::chars_format::general);
                if (result.ec != std::errc{} || result.ptr != end)
                {
                    return std::nullopt;
                }
                return value;
            };
            const auto to_megabytes = [](double value, std::string unit)
            {
                std::transform(
                    unit.begin(), unit.end(), unit.begin(),
                    [](unsigned char character)
                    {
                        return static_cast<char>(std::tolower(character));
                    });
                if (unit == "kb" || unit == "kib")
                {
                    return value / 1024.0;
                }
                if (unit == "gb" || unit == "gib")
                {
                    return value * 1024.0;
                }
                return value;
            };

            const std::string first_unit = match[2].str();
            const std::string second_unit = match[4].matched
                                                ? match[4].str()
                                                : first_unit;
            const std::string effective_first_unit =
                first_unit.empty() ? second_unit : first_unit;
            if (effective_first_unit.empty())
            {
                return std::nullopt;
            }
            const std::string &selected_number =
                match[3].matched ? match[3].str() : match[1].str();
            const auto value = parse_number(selected_number);
            if (!value)
            {
                return std::nullopt;
            }
            return to_megabytes(
                *value,
                match[3].matched ? second_unit : effective_first_unit);
        }

        /// @brief Extracts an estimated disk-space value from DocBook package information.
        ///
        /// Ranges use their upper bound. Admonitions and revision-inactive content
        /// are ignored; an omitted estimate defaults to zero.
        ///
        /// @param package_info Package information section or containing book section.
        /// @param init_system Active init-system revision.
        /// @return Estimated installed disk space in megabytes, or 0.0 if absent.
        /// @throws None.
        double extract_estimated_disk_mb(
            const pugi::xml_node &package_info,
            std::string_view init_system)
        {
            const auto lowercase = [](std::string text)
            {
                std::transform(
                    text.begin(), text.end(), text.begin(),
                    [](unsigned char character)
                    {
                        return static_cast<char>(std::tolower(character));
                    });
                return text;
            };
            const auto read_text = [init_system](const pugi::xml_node &element)
            {
                std::string text;
                collect_text_recursive(element, init_system, text, true);
                return trim_text(std::move(text));
            };
            const auto has_disk_space_label = [&lowercase](const std::string &text)
            {
                return lowercase(text).find("disk space") != std::string::npos;
            };

            for (pugi::xpath_node list_match :
                 package_info.select_nodes(".//segmentedlist"))
            {
                const pugi::xml_node list = list_match.node();
                if (!matches_revision(list, init_system) ||
                    is_in_admonition(list, package_info))
                {
                    continue;
                }

                std::size_t disk_space_index = 0;
                bool found_disk_space_title = false;
                for (pugi::xml_node title : list.children("segtitle"))
                {
                    if (has_disk_space_label(read_text(title)))
                    {
                        found_disk_space_title = true;
                        break;
                    }
                    ++disk_space_index;
                }
                if (!found_disk_space_title)
                {
                    continue;
                }

                for (pugi::xml_node item : list.children("seglistitem"))
                {
                    if (!matches_revision(item, init_system) ||
                        is_in_admonition(item, package_info))
                    {
                        continue;
                    }
                    std::size_t segment_index = 0;
                    for (pugi::xml_node segment : item.children("seg"))
                    {
                        if (segment_index++ != disk_space_index)
                        {
                            continue;
                        }
                        if (const auto estimate =
                                parse_disk_space_value(read_text(segment)))
                        {
                            return *estimate;
                        }
                        break;
                    }
                }
            }

            for (pugi::xpath_node table_match :
                 package_info.select_nodes(".//table | .//informaltable"))
            {
                const pugi::xml_node table = table_match.node();
                if (!matches_revision(table, init_system) ||
                    is_in_admonition(table, package_info))
                {
                    continue;
                }

                std::optional<std::size_t> disk_space_column;
                for (pugi::xpath_node row_match :
                     table.select_nodes(".//row | .//tr"))
                {
                    const pugi::xml_node row = row_match.node();
                    if (!matches_revision(row, init_system) ||
                        is_in_admonition(row, package_info))
                    {
                        continue;
                    }

                    std::vector<std::string> cells;
                    for (pugi::xpath_node cell_match :
                         row.select_nodes("./entry | ./td | ./th"))
                    {
                        const pugi::xml_node cell = cell_match.node();
                        if (matches_revision(cell, init_system) &&
                            !is_in_admonition(cell, package_info))
                        {
                            cells.push_back(read_text(cell));
                        }
                    }

                    for (std::size_t index = 0; index < cells.size(); ++index)
                    {
                        if (has_disk_space_label(cells[index]))
                        {
                            disk_space_column = index;
                            break;
                        }
                    }
                    if (disk_space_column && *disk_space_column < cells.size())
                    {
                        if (const auto estimate =
                                parse_disk_space_value(cells[*disk_space_column]))
                        {
                            return *estimate;
                        }
                    }
                    if (disk_space_column && *disk_space_column < cells.size())
                    {
                        for (std::size_t index = 0; index < cells.size(); ++index)
                        {
                            if (index != *disk_space_column)
                            {
                                if (const auto estimate =
                                        parse_disk_space_value(cells[index]))
                                {
                                    return *estimate;
                                }
                            }
                        }
                    }
                }
            }

            for (pugi::xpath_node paragraph_match :
                 package_info.select_nodes(".//para"))
            {
                const pugi::xml_node paragraph = paragraph_match.node();
                if (!matches_revision(paragraph, init_system) ||
                    is_in_admonition(paragraph, package_info))
                {
                    continue;
                }
                const std::string paragraph_text = read_text(paragraph);
                if (!has_disk_space_label(paragraph_text))
                {
                    continue;
                }
                if (const auto estimate =
                        parse_disk_space_value(paragraph_text))
                {
                    return *estimate;
                }
            }
            return 0.0;
        }

        struct MaterialArtifact
        {
            std::string label;
            SourceArtifact artifact;
        };

        bool is_source_archive(std::string_view filename)
        {
            return filename.ends_with(".tar.xz") || filename.ends_with(".tar.gz") ||
                   filename.ends_with(".tar.bz2") || filename.ends_with(".tar.zst") ||
                   filename.ends_with(".tgz") || filename.ends_with(".tar");
        }

        bool looks_like_downloadable_file(std::string_view filename)
        {
            static constexpr std::string_view extensions[] = {
                ".tar.xz", ".tar.gz", ".tar.bz2", ".tar.zst", ".tgz",
                ".tar", ".zip", ".xz", ".gz", ".bz2", ".patch", ".diff", ".pdf"};
            return std::any_of(std::begin(extensions), std::end(extensions),
                               [filename](std::string_view extension)
                               { return filename.ends_with(extension); });
        }

        /// @brief Tests whether one trimmed command line is an interactive shell wrapper.
        ///
        /// @param line Command line to inspect.
        /// @return True for a standalone bash -e or exit command.
        /// @throws None.
        bool is_noninteractive_wrapper_line(std::string_view line)
        {
            const std::string normalized = trim_text(std::string(line));
            return normalized == "bash -e" || normalized == "exit";
        }

        /// @brief Removes standalone bash -e and exit lines from one shell command.
        ///
        /// @param command Command text, optionally prefixed by a sources-directory change.
        /// @return True when at least one wrapper line was removed.
        /// @throws None.
        bool strip_noninteractive_wrapper_lines(std::string &command)
        {
            std::string prefix;
            std::size_t body_start = 0;
            if (command.starts_with("cd /sources/"))
            {
                const std::size_t prefix_end = command.find("&&\n");
                if (prefix_end != std::string::npos)
                {
                    body_start = prefix_end + 3;
                    prefix = command.substr(0, body_start);
                }
            }

            std::istringstream lines(command.substr(body_start));
            std::string line;
            std::string remaining;
            bool removed_wrapper = false;
            bool has_remaining_line = false;
            while (std::getline(lines, line))
            {
                if (is_noninteractive_wrapper_line(line))
                {
                    removed_wrapper = true;
                    continue;
                }
                if (has_remaining_line)
                    remaining.push_back('\n');
                remaining += line;
                has_remaining_line = true;
            }
            if (!removed_wrapper)
                return false;

            if (trim_text(remaining).empty())
                command.clear();
            else
                command = prefix + remaining;
            return true;
        }

        /// @brief Removes standalone shell wrappers from a collection of build steps.
        ///
        /// @param steps Mutable package steps from a DocBook section.
        /// @return None.
        /// @throws None.
        void strip_noninteractive_wrappers(std::vector<BuildStep> &steps)
        {
            for (BuildStep &step : steps)
            {
                for (std::string &command : step.commands)
                    strip_noninteractive_wrapper_lines(command);
                step.commands.erase(
                    std::remove_if(
                        step.commands.begin(),
                        step.commands.end(),
                        [](const std::string &command)
                        {
                            return trim_text(command).empty();
                        }),
                    step.commands.end());
            }
            steps.erase(
                std::remove_if(
                    steps.begin(),
                    steps.end(),
                    [](const BuildStep &step)
                    {
                        return step.commands.empty();
                    }),
                steps.end());
        }

        void replace_all(std::string &text,
                         std::string_view search,
                         std::string_view replacement)
        {
            size_t position = 0;
            while ((position = text.find(search, position)) != std::string::npos)
            {
                text.replace(position, search.size(), replacement);
                position += replacement.size();
            }
        }

        std::vector<MaterialArtifact> extract_material_artifacts(
            const pugi::xml_node &document_element,
            std::string_view init_system,
            bool patch_page)
        {
            std::vector<MaterialArtifact> materials;
            for (pugi::xpath_node entry_node :
                 document_element.select_nodes(".//varlistentry"))
            {
                pugi::xml_node entry = entry_node.node();
                if (!matches_revision(entry, init_system) ||
                    is_in_admonition(entry, document_element))
                    continue;

                std::string label;
                if (pugi::xml_node term = entry.child("term"))
                {
                    collect_text_recursive(term, init_system, label, true);
                    label = trim_text(std::move(label));
                    const auto separator = label.find(" (");
                    if (separator != std::string::npos)
                        label.resize(separator);
                }

                std::unordered_set<std::string> seen_urls;
                for (pugi::xpath_node para_node : entry.select_nodes(".//listitem/para"))
                {
                    pugi::xml_node para = para_node.node();
                    if (!matches_revision(para, init_system) || is_in_admonition(para, entry))
                        continue;

                    std::string paragraph_text;
                    collect_text_recursive(para, init_system, paragraph_text, true);
                    if (!patch_page &&
                        normalize_name(paragraph_text).starts_with("homepage"))
                        continue;

                    for (pugi::xpath_node link_node : para.select_nodes(".//ulink"))
                    {
                        pugi::xml_node link = link_node.node();
                        if (!matches_revision(link, init_system) || is_in_admonition(link, entry))
                            continue;

                        SourceArtifact artifact;
                        artifact.url = trim_text(link.attribute("url").as_string());
                        if (artifact.url.empty() || artifact.url.ends_with('/'))
                            continue;

                        const auto query_start = artifact.url.find_first_of("?#");
                        const std::string_view url_path(
                            artifact.url.data(),
                            query_start == std::string::npos
                                ? artifact.url.size()
                                : query_start);
                        const auto slash = url_path.find_last_of('/');
                        artifact.filename = slash == std::string_view::npos
                            ? std::string(url_path)
                            : std::string(url_path.substr(slash + 1));
                        if (!patch_page &&
                            !looks_like_downloadable_file(artifact.filename))
                            continue;
                        if (!seen_urls.insert(artifact.url).second)
                            continue;

                        artifact.is_patch = !is_source_archive(artifact.filename) &&
                            (patch_page ||
                             artifact.filename.find(".patch") != std::string::npos ||
                             normalize_name(label).find("patch") != std::string::npos);

                        std::string entry_text;
                        collect_text_recursive(entry, init_system, entry_text, true);
                        static const std::regex material_sha256_expression(
                            R"(SHA256\s+sum:\s*([a-fA-F0-9]{64}))");
                        static const std::regex material_md5_expression(
                            R"(MD5\s+sum:\s*([a-fA-F0-9]{32}))");
                        std::smatch checksum_match;
                        if (std::regex_search(entry_text, checksum_match,
                                              material_sha256_expression))
                        {
                            artifact.hash_algo = "sha256";
                            artifact.checksum = checksum_match[1].str();
                        }
                        else if (std::regex_search(entry_text, checksum_match,
                                                   material_md5_expression))
                        {
                            artifact.hash_algo = "md5";
                            artifact.checksum = checksum_match[1].str();
                        }

                        materials.push_back({label, std::move(artifact)});
                    }
                }
            }
            return materials;
        }

        bool material_matches_node(const MaterialArtifact &material,
                                   const PackageNode &node)
        {
            std::string label_key = normalize_name(material.label);
            if (label_key.empty())
                return false;
            if (label_key == "xzutils")
                label_key = "xz";

            const std::string xml_key = normalize_name(node.xml_id);
            const std::string name_key = normalize_name(node.name);

            std::string xml_suffix = xml_key;
            if (xml_suffix.starts_with("chsystem"))
                xml_suffix = xml_suffix.substr(8);
            else if (xml_suffix.starts_with("chtools"))
                xml_suffix = xml_suffix.substr(7);

            if (xml_suffix == label_key)
                return true;

            const auto matches_name = [&](std::string_view candidate)
            {
                if (!candidate.starts_with(label_key))
                    return false;
                const std::string_view remainder = candidate.substr(label_key.size());
                return remainder.empty() ||
                       (remainder.front() >= '0' && remainder.front() <= '9') ||
                       remainder.starts_with("from");
            };
            if (matches_name(name_key))
                return true;

            std::string lowercase_name = node.name;
            std::transform(lowercase_name.begin(), lowercase_name.end(),
                           lowercase_name.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::tolower(ch)); });
            const auto from_position = lowercase_name.find(" from ");
            if (from_position != std::string::npos)
            {
                const std::string parent_name =
                    normalize_name(std::string_view(node.name).substr(from_position + 6));
                if (matches_name(parent_name))
                    return true;
            }

            return false;
        }

        /// @brief Attaches book-wide downloads and patches to matching recipe nodes.
        ///
        /// Materials are matched by package identity or by an explicit filename reference
        /// in the node's commands, while existing artifacts are deduplicated.
        ///
        /// @param nodes Parsed book nodes to enrich with source artifacts.
        /// @param book_root Root directory containing the book's material lists.
        /// @param entities Entity definitions used to expand material-list documents.
        /// @param init_system Revision whose conditional materials are active.
        /// @return None.
        /// @throws std::runtime_error If entity expansion of a material list fails.
        void merge_material_artifacts(
            std::vector<PackageNode> &nodes,
            const std::filesystem::path &book_root,
            const EntityResolver &entities,
            std::string_view init_system)
        {
            struct MaterialPage
            {
                const char *filename;
                bool patch_page;
            };

            for (const MaterialPage page :
                 {MaterialPage{"chapter03/packages.xml", false},
                  MaterialPage{"chapter03/patches.xml", true}})
            {
                const std::filesystem::path page_path = book_root / page.filename;
                std::ifstream input(page_path);
                if (!input)
                    continue;

                std::stringstream buffer;
                buffer << input.rdbuf();
                const std::string raw_xml = buffer.str();

                EntityResolver page_entities = entities;
                page_entities.load_inline_doctype(raw_xml, page_path.parent_path());
                const std::string expanded = page_entities.expand(raw_xml);

                pugi::xml_document document;
                if (!document.load_string(expanded.c_str()))
                    continue;

                const auto materials = extract_material_artifacts(
                    document.document_element(), init_system, page.patch_page);

                for (const MaterialArtifact &material : materials)
                {
                    for (PackageNode &node : nodes)
                    {
                        const bool referenced_by_command =
                            !material.artifact.filename.empty() &&
                            std::any_of(
                                node.steps.begin(), node.steps.end(),
                                [&](const BuildStep &step)
                                {
                                    return std::any_of(
                                        step.commands.begin(), step.commands.end(),
                                        [&](const std::string &command)
                                        {
                                            return command.find(
                                                       material.artifact.filename) !=
                                                   std::string::npos;
                                        });
                                });
                        if (page.patch_page && !referenced_by_command)
                        {
                            bool references_patch = false;
                            const std::string label_key = normalize_name(material.label);
                            std::string xml_key = normalize_name(node.xml_id);
                            if (xml_key.starts_with("chsystem"))
                                xml_key = xml_key.substr(8);
                            else if (xml_key.starts_with("chtools"))
                                xml_key = xml_key.substr(7);
                            references_patch = !label_key.empty() &&
                                               xml_key == label_key;
                            if (!references_patch)
                                continue;
                        }
                        else if (!page.patch_page &&
                                 !material_matches_node(material, node) &&
                                 !referenced_by_command)
                        {
                            continue;
                        }

                        const bool already_present = std::any_of(
                            node.artifacts.begin(), node.artifacts.end(),
                            [&](const SourceArtifact &existing)
                            {
                                return existing.url == material.artifact.url ||
                                       existing.filename == material.artifact.filename;
                            });
                        if (!already_present)
                            node.artifacts.push_back(material.artifact);
                    }
                }
            }
        }

        /// @brief One file listed in a grouped page's package list.
        struct GroupedPackageEntry
        {
            /// @brief Path as listed (may contain a directory, e.g. `gstreamer/x.tar.xz`).
            std::string path;
            /// @brief Path appended to the download base URL.
            std::string url_path;
            /// @brief MD5 checksum when the list provides one.
            std::string md5;
            /// @brief The list line with normalized spacing, fed to `while read` loops.
            std::string raw_line;
        };

        /// @brief A package list written with `cat > NAME << EOF` on a grouped page.
        struct GroupedPackageList
        {
            std::string name;
            std::vector<GroupedPackageEntry> entries;
        };

        /// @brief How a grouped page iterates over its member packages.
        enum class GroupLoopKind
        {
            /// @brief `for package in $(grep ... LIST)`.
            ForList,
            /// @brief `while read -r line; do ... done < LIST`.
            WhileRead,
            /// @brief `for package in word {brace,expansion} glob-*`.
            ForWords
        };

        /// @brief One iteration of a grouped-page loop.
        struct GroupLoopItem
        {
            /// @brief Resume-unit file name (list path, or the loop word).
            std::string unit;
            /// @brief Matching list path, empty when the item is not from a list.
            std::string list_path;
            std::string url_path;
            std::string md5;
            std::string raw_line;
            /// @brief Loop word for ForWords loops.
            std::string word;
        };

        /// @brief A detected member-package loop of a grouped page.
        struct GroupLoop
        {
            GroupLoopKind kind = GroupLoopKind::ForList;
            std::size_t step_index = 0;
            std::vector<GroupLoopItem> items;
        };

        /// @brief Tells whether a list entry names a source archive.
        /// @param path File name or path.
        /// @return True for tar, tgz, and zip archives.
        /// @throws None.
        bool is_group_member_archive(std::string_view path)
        {
            return path.ends_with(".tar.xz") || path.ends_with(".tar.gz") ||
                   path.ends_with(".tar.bz2") || path.ends_with(".tar.zst") ||
                   path.ends_with(".tar.lz") || path.ends_with(".tgz") ||
                   path.ends_with(".zip");
        }

        /// @brief Extracts every `cat > NAME << EOF` package list from a command.
        ///
        /// @details Accepts `md5  file`, `md5 dir/ file` (Xorg Legacy), and
        /// bare `path` lines; comments and non-archive lines are skipped.
        ///
        /// @param command Shell command text with entities expanded.
        /// @return Lists with at least one archive entry.
        /// @throws None.
        std::vector<GroupedPackageList> parse_package_lists(const std::string &command)
        {
            static const std::regex heredoc_start(
                R"(cat\s*>\s*([^\s<>]+)\s*<<\s*['"]?([A-Za-z_]+)['"]?[^\n]*\n)");
            static const std::regex md5_token("^[0-9a-fA-F]{32}$");
            std::vector<GroupedPackageList> lists;
            auto search_from = command.cbegin();
            std::smatch match;
            while (std::regex_search(search_from, command.cend(), match, heredoc_start))
            {
                GroupedPackageList list;
                list.name = match[1].str();
                const std::string terminator = match[2].str();
                std::istringstream body(std::string(match[0].second, command.cend()));
                std::string line;
                while (std::getline(body, line))
                {
                    if (trim_text(line) == terminator)
                        break;
                    std::istringstream tokens_stream(line);
                    std::vector<std::string> tokens;
                    for (std::string token; tokens_stream >> token;)
                        tokens.push_back(token);
                    if (tokens.empty() || tokens.front().starts_with('#'))
                        continue;
                    GroupedPackageEntry entry;
                    if (std::regex_match(tokens.front(), md5_token) && tokens.size() == 2)
                    {
                        entry.md5 = tokens[0];
                        entry.path = entry.url_path = tokens[1];
                    }
                    else if (std::regex_match(tokens.front(), md5_token) &&
                             tokens.size() == 3 && tokens[1].ends_with('/'))
                    {
                        entry.md5 = tokens[0];
                        entry.path = tokens[2];
                        entry.url_path = tokens[1] + tokens[2];
                    }
                    else if (tokens.size() == 1)
                    {
                        entry.path = entry.url_path = tokens[0];
                    }
                    else
                    {
                        continue;
                    }
                    if (!is_group_member_archive(entry.path))
                        continue;
                    for (std::size_t index = 0; index < tokens.size(); ++index)
                        entry.raw_line += (index ? " " : "") + tokens[index];
                    list.entries.push_back(std::move(entry));
                }
                if (!list.entries.empty())
                    lists.push_back(std::move(list));
                search_from = match[0].second;
            }
            return lists;
        }

        /// @brief Finds the download base URL used by a grouped page's wget call.
        /// @param commands Download-section commands.
        /// @return `-B URL` or `url=URL` value with a trailing slash, or empty.
        /// @throws None.
        std::string find_download_base_url(const std::string &commands)
        {
            static const std::regex base_option(R"(-B\s+['"]?([^\s'"\\]+))");
            static const std::regex url_variable(R"((?:^|[\s;&])url=['"]?([^\s'"\\]+))");
            std::smatch match;
            std::string url;
            if (std::regex_search(commands, match, base_option))
                url = match[1].str();
            else if (std::regex_search(commands, match, url_variable))
                url = match[1].str();
            if (!url.empty() && url.find("://") != std::string::npos && !url.ends_with('/'))
                url += '/';
            return url.find("://") == std::string::npos ? std::string() : url;
        }

        /// @brief Expands shell brace expressions such as `{Vulkan-{Loader,Tools},glslang}`.
        /// @param word One whitespace-free word.
        /// @return Expanded words in shell order.
        /// @throws None.
        std::vector<std::string> expand_braces(const std::string &word)
        {
            const std::size_t open = word.find('{');
            if (open == std::string::npos)
                return {word};
            int depth = 0;
            std::size_t close = std::string::npos;
            std::vector<std::size_t> commas;
            for (std::size_t index = open; index < word.size(); ++index)
            {
                if (word[index] == '{')
                    ++depth;
                else if (word[index] == '}' && --depth == 0)
                {
                    close = index;
                    break;
                }
                else if (word[index] == ',' && depth == 1)
                    commas.push_back(index);
            }
            if (close == std::string::npos || commas.empty())
                return {word};
            std::vector<std::string> result;
            const std::string prefix = word.substr(0, open);
            const std::string suffix = word.substr(close + 1);
            std::size_t start = open + 1;
            commas.push_back(close);
            for (const std::size_t end : commas)
            {
                for (std::string &expanded :
                     expand_braces(prefix + word.substr(start, end - start) + suffix))
                    result.push_back(std::move(expanded));
                start = end + 1;
            }
            return result;
        }

        /// @brief Tells whether a loop word names a given archive file.
        /// @param word Loop word, possibly a glob such as `speex-*`.
        /// @param filename Archive base name.
        /// @return True for `word-<version>...` names or glob matches.
        /// @throws None.
        bool loop_word_matches(const std::string &word, const std::string &filename)
        {
            if (word.find_first_of("*?[") != std::string::npos)
                return fnmatch(word.c_str(), filename.c_str(), 0) == 0;
            return filename.starts_with(word + "-") && is_group_member_archive(filename);
        }

        /// @brief Detects a member-package loop in one installation command.
        ///
        /// @param command Installation command block.
        /// @param lists Package lists created on the same page.
        /// @param artifacts Source artifacts already known for the page.
        /// @return The loop with one item per member, or no value.
        /// @throws None.
        std::optional<GroupLoop> detect_group_loop(
            const std::string &command,
            const std::vector<GroupedPackageList> &lists,
            const std::vector<SourceArtifact> &artifacts)
        {
            static const std::regex for_list(R"(for\s+package\s+in\s+\$\(([^)]*)\))");
            static const std::regex while_read(R"(while\s+read\b)");
            static const std::regex done_redirect(R"(done\s*<\s*([^\s;&|]+)\s*$)");
            static const std::regex for_words(
                R"((?:^|\n)\s*for\s+package\s+in\s+([^\n;$`()]+?)\s*(?:;\s*do\b|\n\s*do\b))");

            const auto find_list = [&](const std::string &text) -> const GroupedPackageList *
            {
                for (const GroupedPackageList &list : lists)
                {
                    if (text.find(list.name) != std::string::npos)
                        return &list;
                }
                // "legacy.md5" generated from "legacy.dat": same stem.
                for (const GroupedPackageList &list : lists)
                {
                    const std::string stem = list.name.substr(0, list.name.find('.'));
                    if (!stem.empty() && text.find(stem + ".") != std::string::npos)
                        return &list;
                }
                return lists.size() == 1 ? &lists.front() : nullptr;
            };
            const auto list_items = [](const GroupedPackageList &list)
            {
                std::vector<GroupLoopItem> items;
                for (const GroupedPackageEntry &entry : list.entries)
                    items.push_back({entry.path, entry.path, entry.url_path, entry.md5,
                                     entry.raw_line, {}});
                return items;
            };

            // Every loop form names "package" or "while"; skip the regexes otherwise.
            const bool mentions_package = command.find("package") != std::string::npos;
            GroupLoop loop;
            std::smatch match;
            if (mentions_package && std::regex_search(command, match, for_list))
            {
                const GroupedPackageList *list = find_list(match[1].str());
                if (list == nullptr)
                    return std::nullopt;
                loop.kind = GroupLoopKind::ForList;
                loop.items = list_items(*list);
                return loop;
            }
            if (command.find("while") != std::string::npos &&
                std::regex_search(command, while_read) &&
                std::regex_search(command, match, done_redirect))
            {
                const GroupedPackageList *list = find_list(match[1].str());
                if (list == nullptr)
                    return std::nullopt;
                loop.kind = GroupLoopKind::WhileRead;
                loop.items = list_items(*list);
                return loop;
            }
            if (mentions_package && std::regex_search(command, match, for_words))
            {
                std::istringstream words_stream(match[1].str());
                std::vector<std::string> words;
                for (std::string word; words_stream >> word;)
                {
                    for (std::string &expanded : expand_braces(word))
                        words.push_back(std::move(expanded));
                }
                if (words.empty())
                    return std::nullopt;
                loop.kind = GroupLoopKind::ForWords;
                for (const std::string &word : words)
                {
                    GroupLoopItem item;
                    item.unit = word;
                    item.word = word;
                    bool matched = false;
                    for (const GroupedPackageList &list : lists)
                    {
                        for (const GroupedPackageEntry &entry : list.entries)
                        {
                            const std::string base = entry.path.substr(entry.path.rfind('/') + 1);
                            if (!matched && loop_word_matches(word, base))
                            {
                                item.list_path = entry.path;
                                item.url_path = entry.url_path;
                                item.md5 = entry.md5;
                                matched = true;
                            }
                        }
                    }
                    for (const SourceArtifact &artifact : artifacts)
                        matched = matched || loop_word_matches(word, artifact.filename);
                    if (!matched)
                        return std::nullopt;
                    loop.items.push_back(std::move(item));
                }
                return loop;
            }
            return std::nullopt;
        }

        /// @brief Quotes a word for the shell.
        /// @param value Text to quote.
        /// @return Single-quoted text.
        /// @throws None.
        std::string single_quote(const std::string &value)
        {
            std::string quoted = "'";
            for (const char character : value)
                quoted += character == '\'' ? std::string("'\\''") : std::string(1, character);
            return quoted + "'";
        }

        /// @brief Rewrites a group loop so it processes exactly one member.
        /// @param command Original loop command.
        /// @param loop Detected loop.
        /// @param item Member to keep.
        /// @return Command iterating over that member only.
        /// @throws None.
        std::string render_group_loop_item(
            const std::string &command,
            const GroupLoop &loop,
            const GroupLoopItem &item)
        {
            static const std::regex for_list(R"(for\s+package\s+in\s+\$\([^)]*\))");
            static const std::regex done_redirect(R"(done\s*<\s*[^\s;&|]+\s*$)");
            static const std::regex for_words(
                R"(((?:^|\n)\s*for\s+package\s+in\s+)[^\n;$`()]+?(\s*(?:;\s*do\b|\n\s*do\b)))");
            switch (loop.kind)
            {
            case GroupLoopKind::ForList:
                return std::regex_replace(
                    command, for_list, "for package in " + single_quote(item.list_path),
                    std::regex_constants::format_first_only);
            case GroupLoopKind::WhileRead:
                return std::regex_replace(
                    command, done_redirect,
                    "done <<'ALFS_GROUP_MEMBER'\n" + item.raw_line + "\nALFS_GROUP_MEMBER",
                    std::regex_constants::format_first_only);
            case GroupLoopKind::ForWords:
            {
                // Globs must stay unquoted so the shell can expand them.
                const std::string word =
                    item.word.find_first_of("*?[") != std::string::npos
                        ? item.word
                        : single_quote(item.word);
                std::string replacement = "$1" + word + "$2";
                return std::regex_replace(command, for_words, replacement,
                                          std::regex_constants::format_first_only);
            }
            }
            return command;
        }

        /// @brief Tells whether an XML id names the shared init-script package page.
        /// @param xml_id Section id.
        /// @return True for `systemd-units` and `bootscripts`.
        /// @throws None.
        bool is_init_script_package_id(std::string_view xml_id)
        {
            return xml_id == "systemd-units" || xml_id == "bootscripts";
        }

        /// @brief Returns the shared init-script page a link points to.
        /// @param link `xref` (linkend) or `ulink` (e.g. GLFS linking BLFS'
        ///        `.../introduction/bootscripts.html`).
        /// @return `systemd-units`, `bootscripts`, or empty.
        /// @throws None.
        std::string init_script_page_of(const pugi::xml_node &link)
        {
            std::string target = link.attribute("linkend").as_string();
            if (target.empty())
            {
                target = link.attribute("url").as_string();
                target = target.substr(target.rfind('/') + 1);
                if (target.ends_with(".html"))
                    target.resize(target.size() - 5);
            }
            return is_init_script_package_id(target) ? target : std::string();
        }

        /// @brief Classifies a package subsection that installs its boot script
        ///        or systemd unit ("Boot Script" / "Systemd Unit").
        ///
        /// @param section Subsection element (sect2/sect3) with an id.
        /// @param init_system Active revision.
        /// @param[out] source_page `systemd-units` or `bootscripts` when the
        ///        subsection installs from that shared tarball, else empty.
        /// @return True when the subsection belongs at the end of its package.
        /// @throws None.
        bool is_init_script_section(
            const pugi::xml_node &section,
            std::string_view init_system,
            std::string &source_page)
        {
            source_page.clear();
            for (pugi::xpath_node match : section.select_nodes(".//xref[@linkend] | .//ulink[@url]"))
            {
                const pugi::xml_node xref = match.node();
                const std::string linkend = init_script_page_of(xref);
                if (linkend.empty())
                    continue;
                // Only links of this subsection itself count, not those of a
                // nested subsection (which is merged on its own).
                pugi::xml_node owner = xref.parent();
                while (owner && owner != section && !is_section_element(owner.name()))
                    owner = owner.parent();
                if (owner != section)
                    continue;
                bool active = true;
                for (pugi::xml_node current = xref; current && current != section.parent();
                     current = current.parent())
                    active = active && matches_revision(current, init_system);
                if (active)
                {
                    source_page = linkend;
                    return true;
                }
            }
            std::string title;
            collect_text_recursive(section.child("title"), init_system, title);
            std::string lowered = trim_text(title);
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
            static const std::regex unit_title(
                R"(^(systemd units?|boot ?scripts?|init scripts?|systemd units? and boot ?scripts?)$)");
            return std::regex_match(lowered, unit_title);
        }

        /// @brief Wraps a `make install-<name>` command so it runs inside a
        ///        temporary extraction of the shared init-script tarball.
        /// @param command Book command, e.g. `make install-httpd`.
        /// @param tarball Tarball file name inside /sources.
        /// @return Self-contained shell command that cleans up after itself.
        /// @throws None.
        std::string wrap_init_script_command(const std::string &command,
                                             const std::string &tarball)
        {
            return "_alfs_init_tree=$(mktemp -d /sources/.alfs-init.XXXXXX) &&\n"
                   "tar -xf '/sources/" + tarball + "' -C \"$_alfs_init_tree\" "
                   "--strip-components=1 &&\n"
                   "( cd \"$_alfs_init_tree\" &&\n" + command + "\n)\n"
                   "_alfs_init_rc=$?\n"
                   "rm -rf \"$_alfs_init_tree\"\n"
                   "unset _alfs_init_tree\n"
                   "[ \"$_alfs_init_rc\" = 0 ]";
        }

        /// @brief Associates a book XML file with its hierarchical menu location.
        struct OrderedBookFile
        {
            std::filesystem::path path;
            std::vector<std::string> menu_path;
        };

        /// @brief Receives one book page with its entities and entity-expanded XML.
        using BookFileVisitor = std::function<void(
            const OrderedBookFile &file,
            const EntityResolver &file_entities,
            const std::string &expanded_xml)>;

        /// @brief Reads a whole book XML file.
        ///
        /// @param path XML file to read.
        /// @return File contents.
        /// @throws std::runtime_error If the file cannot be opened.
        std::string read_book_file(const std::filesystem::path &path)
        {
            std::ifstream input(path);
            if (!input)
                throw std::runtime_error(
                    "Unable to open book XML file '" + path.string() + "'.");
            std::stringstream source;
            source << input.rdbuf();
            return source.str();
        }

        /// @brief Visits the book's XML files in book order, reading and expanding each once.
        ///
        /// @details Files reachable from `index.xml` are visited in XInclude
        /// order (pre-order, before their own includes) with their menu
        /// hierarchy; without `index.xml` every XML file is visited in path
        /// order. Each file is read and entity-expanded once and handed to
        /// @p visitor, so callers do not parse the book a second time.
        ///
        /// @param book_root Root directory of the checked-out book.
        /// @param book_entities Entity definitions loaded from the book.
        /// @param init_system Init system used to select revision-specific titles.
        /// @param visitor Called once per file, in book order.
        /// @throws std::runtime_error If a traversed XML file cannot be opened.
        void visit_book_files(
            const std::filesystem::path &book_root,
            const EntityResolver &book_entities,
            std::string_view init_system,
            const BookFileVisitor &visitor)
        {
            namespace fs = std::filesystem;
            const fs::path canonical_root =
                fs::weakly_canonical(book_root);
            std::set<fs::path> visited;

            std::function<void(const fs::path &, std::vector<std::string>)> visit =
                [&](const fs::path &path, std::vector<std::string> menu_path)
            {
                std::error_code ec;
                const fs::path canonical = fs::weakly_canonical(path, ec);
                if (path.extension() != ".xml")
                {
                    return;
                }
                if (ec || !fs::exists(canonical) || !fs::is_regular_file(canonical))
                    throw std::runtime_error(
                        "Unable to open book XML file '" + path.string() + "'.");
                if (!visited.insert(canonical).second)
                    return;

                const fs::path relative = canonical.lexically_relative(canonical_root);
                if (relative.empty() || *relative.begin() == "..")
                {
                    return;
                }
                const std::string raw_xml = read_book_file(canonical);
                EntityResolver file_entities = book_entities;
                file_entities.load_inline_doctype(raw_xml, canonical.parent_path());
                const std::string expanded_xml = file_entities.expand(raw_xml);
                visitor(OrderedBookFile{canonical, menu_path}, file_entities, expanded_xml);

                pugi::xml_document doc;
                if (!doc.load_string(expanded_xml.c_str()))
                {
                    return;
                }
                std::vector<std::string> include_menu_path = menu_path;
                const std::string_view root_name = doc.document_element().name();
                if (root_name == "part" || root_name == "chapter")
                {
                    std::string title;
                    collect_text_recursive(
                        doc.document_element().child("title"), init_system, title);
                    if (!title.empty() &&
                        (include_menu_path.empty() || include_menu_path.back() != title))
                        include_menu_path.push_back(std::move(title));
                }
                if (root_name == "sect1")
                {
                    size_t include_count = 0;
                    for (pugi::xml_node child : doc.document_element().children("xi:include"))
                    {
                        (void)child;
                        ++include_count;
                    }
                    if (include_count > 1)
                    {
                        std::string title;
                        collect_text_recursive(
                            doc.document_element().child("title"), init_system, title);
                        if (!title.empty() &&
                            (include_menu_path.empty() || include_menu_path.back() != title))
                            include_menu_path.push_back(std::move(title));
                    }
                }
                std::function<void(const pugi::xml_node &)> visit_includes =
                    [&](const pugi::xml_node &node)
                {
                    for (const pugi::xml_node child : node.children())
                    {
                        if (std::string_view(child.name()) == "xi:include")
                        {
                            const std::string href = child.attribute("href").as_string();
                            const std::string_view xpointer = child.attribute("xpointer").as_string();
                            if (!href.empty() && xpointer.empty() &&
                                href.find("://") == std::string::npos)
                            {
                                visit(canonical.parent_path() / href, include_menu_path);
                            }
                        }
                        else
                        {
                            visit_includes(child);
                        }
                    }
                };
                visit_includes(doc);
            };

            if (fs::exists(book_root / "index.xml"))
            {
                visit(book_root / "index.xml", {});
            }
            else
            {
                std::vector<OrderedBookFile> files;
                for (const auto &entry : fs::recursive_directory_iterator(book_root))
                {
                    if (entry.is_regular_file() && entry.path().extension() == ".xml")
                    {
                        files.push_back({fs::weakly_canonical(entry.path()), {}});
                    }
                }
                std::sort(files.begin(), files.end(),
                          [](const OrderedBookFile &left, const OrderedBookFile &right)
                          { return left.path < right.path; });
                for (const OrderedBookFile &file : files)
                {
                    const std::string raw_xml = read_book_file(file.path);
                    EntityResolver file_entities = book_entities;
                    file_entities.load_inline_doctype(raw_xml, file.path.parent_path());
                    visitor(file, file_entities, file_entities.expand(raw_xml));
                }
            }
        }
        /// @brief Trims leading and trailing ASCII whitespace from a string_view.
        ///
        /// @param sv Input string view.
        /// @return Trimmed copy.
        /// @throws None.
        std::string trim_copy(std::string_view sv)
        {
            std::size_t first = 0;
            while (first < sv.size() &&
                   std::isspace(static_cast<unsigned char>(sv[first])))
                ++first;
            std::size_t last = sv.size();
            while (last > first &&
                   std::isspace(static_cast<unsigned char>(sv[last - 1])))
                --last;
            return std::string(sv.substr(first, last - first));
        }

        /// @brief Expands a DocBook <replaceable> placeholder into a safe shell value.
        ///
        /// @param raw_inner Raw text inside `<replaceable>...</replaceable>`.
        /// @param paper_size Configured paper size (defaults to "A4" if empty).
        /// @return Expanded value with outer `<` and `>` stripped.
        /// @throws None.
        std::string expand_replaceable_placeholder(
            std::string_view raw_inner,
            std::string_view paper_size)
        {
            std::string inner = trim_copy(raw_inner);
            if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
                inner = trim_copy(inner.substr(1, inner.size() - 2));

            std::string lower;
            lower.reserve(inner.size());
            for (const unsigned char ch : inner)
                lower.push_back(static_cast<char>(std::tolower(ch)));

            if (inner == "paper_size")
                return paper_size.empty() ? "A4" : std::string(paper_size);
            if (inner == "PREFIX")
                return "/usr";
            if (lower == "username" || lower == "user running xorg")
                return "tester";
            if (inner == "N" || inner == "4")
                return "4";
            if (lower.find("password") != std::string::npos ||
                lower.find("secret") != std::string::npos ||
                lower.find("passphrase") != std::string::npos)
                return "alfs-default";
            return inner;
        }

        /// @brief Recursively collects `<userinput>` text while expanding `<replaceable>` nodes.
        ///
        /// @param node Current XML node.
        /// @param init_system Active init system filter.
        /// @param paper_size Configured paper size.
        /// @param out Output string buffer.
        /// @throws None.
        void collect_userinput_text(
            const pugi::xml_node &node,
            const std::string &init_system,
            const std::string &paper_size,
            std::string &out)
        {
            for (pugi::xml_node child : node.children())
            {
                if (child.type() == pugi::node_pcdata ||
                    child.type() == pugi::node_cdata)
                {
                    out += child.value();
                    continue;
                }
                if (child.type() != pugi::node_element)
                    continue;
                if (!matches_revision(child, init_system))
                    continue;
                const std::string_view name = child.name();
                if (DocBookXml::is_admonition_element(name))
                    continue;
                if (name == "replaceable")
                {
                    std::string inner;
                    collect_text_recursive(child, init_system, inner);
                    out += expand_replaceable_placeholder(inner, paper_size);
                    continue;
                }
                collect_userinput_text(child, init_system, paper_size, out);
            }
        }

        /// @brief Renders a `<screen><userinput>` node, converting `<prompt>` sequences into heredocs.
        ///
        /// @param ui_node The `<userinput>` XML node.
        /// @param init_system Active init system filter.
        /// @param paper_size Configured paper size.
        /// @return Rendered shell command block.
        /// @throws None.
        std::string render_userinput_commands(
            const pugi::xml_node &ui_node,
            const std::string &init_system,
            const std::string &paper_size)
        {
            bool has_prompt = false;
            for (const pugi::xpath_node &p : ui_node.select_nodes(".//prompt"))
            {
                if (matches_revision(p.node(), init_system) &&
                    !DocBookXml::is_in_admonition(p.node(), ui_node))
                {
                    has_prompt = true;
                    break;
                }
            }
            if (!has_prompt)
            {
                std::string cmd_block;
                collect_userinput_text(ui_node, init_system, paper_size, cmd_block);
                return cmd_block;
            }

            std::string command_part;
            std::vector<std::pair<std::string, std::string>> prompt_responses;
            bool seen_prompt = false;

            for (pugi::xml_node child : ui_node.children())
            {
                if (child.type() == pugi::node_pcdata ||
                    child.type() == pugi::node_cdata)
                {
                    if (!seen_prompt)
                        command_part += child.value();
                    else
                        prompt_responses.back().second += child.value();
                    continue;
                }
                if (child.type() != pugi::node_element ||
                    !matches_revision(child, init_system) ||
                    DocBookXml::is_in_admonition(child, ui_node))
                    continue;

                const std::string_view name = child.name();
                if (name == "prompt")
                {
                    seen_prompt = true;
                    std::string prompt_text;
                    collect_text_recursive(child, init_system, prompt_text);
                    prompt_responses.emplace_back(std::move(prompt_text), std::string{});
                }
                else
                {
                    std::string piece;
                    if (name == "replaceable")
                    {
                        std::string inner;
                        collect_text_recursive(child, init_system, inner);
                        piece = expand_replaceable_placeholder(inner, paper_size);
                    }
                    else
                    {
                        collect_userinput_text(child, init_system, paper_size, piece);
                    }
                    if (!seen_prompt)
                        command_part += piece;
                    else
                        prompt_responses.back().second += piece;
                }
            }

            while (!command_part.empty() &&
                   (command_part.back() == '\n' || command_part.back() == '\r' ||
                    command_part.back() == ' ' || command_part.back() == '\t'))
            {
                command_part.pop_back();
            }

            std::string out = command_part + " << \"ALFS_PROMPT_EOF\"\n";
            for (const auto &[prompt_text, raw_resp] : prompt_responses)
            {
                std::string resp = trim_copy(raw_resp);
                if (resp.empty())
                {
                    std::string lower_prompt;
                    lower_prompt.reserve(prompt_text.size());
                    for (const unsigned char ch : prompt_text)
                        lower_prompt.push_back(static_cast<char>(std::tolower(ch)));
                    if (lower_prompt.find("password") != std::string::npos ||
                        lower_prompt.find("passphrase") != std::string::npos)
                        resp = "alfs-default";
                }
                out += resp + "\n";
            }
            out += "ALFS_PROMPT_EOF";
            return out;
        }

        /// @brief Finds the first unexpanded non-predefined XML entity reference in a command.
        ///
        /// @param command Rendered shell command block to validate.
        /// @return Entity reference such as `&version;`, or no value when none remain.
        /// @throws None.
        [[nodiscard]] std::optional<std::string> find_unexpanded_entity(
            std::string_view command)
        {
            // Hand-written scanner for &([A-Za-z][A-Za-z0-9._-]*); -- this runs
            // on every rendered command block, where std::regex dominated.
            const auto is_name_character = [](char character)
            {
                return std::isalnum(static_cast<unsigned char>(character)) != 0 ||
                       character == '.' || character == '_' || character == '-';
            };
            std::size_t position = command.find('&');
            while (position != std::string_view::npos)
            {
                std::size_t name_end = position + 1;
                if (name_end < command.size() &&
                    std::isalpha(static_cast<unsigned char>(command[name_end])) != 0)
                {
                    while (name_end < command.size() && is_name_character(command[name_end]))
                    {
                        ++name_end;
                    }
                    if (name_end < command.size() && command[name_end] == ';')
                    {
                        const std::string_view name =
                            command.substr(position + 1, name_end - position - 1);
                        if (name != "amp" && name != "lt" && name != "gt" &&
                            name != "quot" && name != "apos")
                        {
                            return std::string(command.substr(position, name_end + 1 - position));
                        }
                        position = command.find('&', name_end + 1);
                        continue;
                    }
                }
                position = command.find('&', position + 1);
            }
            return std::nullopt;
        }
    } // namespace

    BookLoader::BookLoader(std::unique_ptr<const BookPolicy> policy,
                           std::string init_system,
                           std::string paper_size)
        : policy_(std::move(policy)),
          init_system_(std::move(init_system)),
          paper_size_(std::move(paper_size))
    {
        if (!policy_)
            throw std::invalid_argument("Book policy must not be null");
    }

    const BookPolicy &BookLoader::policy() const { return *policy_; }

    const std::string &BookLoader::init_system() const { return init_system_; }

    std::optional<PackageNode> BookLoader::parse_package_xml(
        const std::string &resolved_xml_content,
        ExecContext context) const
    {
        return parse_package_xml_impl(resolved_xml_content, context);
    }

    void BookLoader::extract_bootstrap_setup(
        const std::filesystem::path &book_root,
        std::string_view init_system,
        BuildPlan &plan)
    {
        BootstrapSetup::extract_bootstrap_setup(book_root, init_system, plan);
    }

    /// @brief Parses package information and installation commands from DocBook XML.
    ///
    /// @param resolved_xml_content XML content with entities already expanded.
    /// @param default_context Execution context assigned to parsed build steps.
    /// @return Parsed package node, or no value for invalid or unsupported XML.
    /// @throws None.
    std::optional<PackageNode> BookLoader::parse_package_xml_impl(
        const std::string &resolved_xml_content,
        ExecContext default_context) const
    {
        pugi::xml_document doc;
        pugi::xml_parse_result res = doc.load_string(
            resolved_xml_content.c_str(), pugi::parse_default | pugi::parse_pi);
        if (!res)
        {
            return std::nullopt;
        }

        pugi::xml_node section = doc.document_element();
        const std::string_view section_name = section.name();
        if (!is_section_element(section_name) || !matches_revision(section, init_system_))
            return std::nullopt;

        PackageNode node;
        node.book = policy_->book_source();
        node.context = default_context;
        node.xml_id = section.attribute("id").as_string();
        if (node.xml_id.empty())
            return std::nullopt;

        node.node_id = policy_->node_prefix() + node.xml_id;
        for (pugi::xml_node child : section.children())
        {
            if (child.type() != pugi::node_pi ||
                std::string_view(child.name()) != "dbhtml")
                continue;
            static const std::regex filename_pattern(
                R"(filename\s*=\s*["']([^"'/]+)\.html?["'])");
            std::smatch match;
            const std::string value = child.value();
            if (std::regex_search(value, match, filename_pattern) &&
                match[1].str() != node.xml_id)
                node.html_name = match[1].str();
            break;
        }

        std::string title_text;
        if (pugi::xml_node title_node = section.child("title"))
        {
            collect_text_recursive(title_node, init_system_, title_text);
        }
        node.name = std::move(title_text);

        pugi::xml_node pkg_sect;
        if (section.attribute("role").as_string() == std::string_view("package"))
        {
            pkg_sect = section;
        }
        else
        {
            for (pugi::xml_node child : section.children())
            {
                if (is_section_element(child.name()) &&
                    std::string_view(child.attribute("role").as_string()) == "package")
                {
                    pkg_sect = child;
                    break;
                }
            }
            if (!pkg_sect && section_name != "sect1")
                pkg_sect = section.select_node(".//*[@role='package']").node();
        }
        node.auto_schedule = static_cast<bool>(pkg_sect);
        const pugi::xml_node dependency_sect = pkg_sect ? pkg_sect : section;
        node.estimated_sbu = extract_estimated_sbu(dependency_sect, init_system_);
        node.estimated_disk_mb =
            extract_estimated_disk_mb(dependency_sect, init_system_);
        const bool include_external_links =
            policy_->include_external_dependency_links(static_cast<bool>(pkg_sect));
        node.dependencies.required = extract_dep_links(
            dependency_sect, "required", init_system_, include_external_links);
        node.dependencies.recommended = extract_dep_links(
            dependency_sect, "recommended", init_system_, include_external_links);
        node.dependencies.optional = extract_dep_links(
            dependency_sect, "optional", init_system_, include_external_links);
        // Links marked role="runtime" ("Required/Optional (Postinstall)") must
        // be installed *after* the package; keeping them as build-time edges
        // creates artificial cycles such as cups -> cups-filters -> cups.
        node.dependencies.runtime_required = extract_dep_links(
            dependency_sect, "required", init_system_, include_external_links, true);
        node.dependencies.runtime_recommended = extract_dep_links(
            dependency_sect, "recommended", init_system_, include_external_links, true);
        node.dependencies.runtime_optional = extract_dep_links(
            dependency_sect, "optional", init_system_, include_external_links, true);
        if (pkg_sect)
        {
            node.artifacts = extract_artifacts(pkg_sect, init_system_);
            node.dependency_sections =
                extract_dependency_section_links(pkg_sect, init_system_);
        }
        else if (is_init_script_package_id(node.xml_id))
        {
            // "BLFS Systemd Units" / "BLFS Boot Scripts" pages have no package
            // overview; their tarball is listed in the page body.
            node.artifacts = extract_artifacts(section, init_system_);
        }

        pugi::xml_node download_sect;
        if (section_name == "sect1")
        {
            for (pugi::xml_node candidate : section.children("sect2"))
            {
                std::string title;
                collect_text_recursive(candidate.child("title"), init_system_, title);
                if (title.starts_with("Downloading"))
                {
                    download_sect = candidate;
                    break;
                }
            }
        }
        else if (!section_name.empty())
        {
            for (pugi::xml_node candidate : section.children())
            {
                if (!is_section_element(candidate.name()))
                    continue;
                std::string title;
                collect_text_recursive(candidate.child("title"), init_system_, title);
                if (title.starts_with("Downloading"))
                {
                    download_sect = candidate;
                    break;
                }
            }
        }

        std::vector<pugi::xml_node> installation_sections;
        if (section.attribute("role").as_string() == std::string_view("installation"))
        {
            installation_sections.push_back(section);
        }
        else if (section_name == "sect1")
        {
            for (pugi::xml_node candidate : section.children())
            {
                // The "Downloading ..." section is collected separately as
                // download steps; treating it as an installation section too
                // would replay its commands (including wget) inside the
                // network-isolated sandbox.
                if (!is_section_element(candidate.name()) ||
                    !matches_revision(candidate, init_system_) ||
                    candidate == download_sect)
                    continue;

                const std::string_view role =
                    candidate.attribute("role").as_string();
                if (role == "installation")
                {
                    installation_sections.push_back(candidate);
                    continue;
                }
                if (!role.empty())
                    continue;

                const pugi::xpath_node_set userinputs =
                    candidate.select_nodes(".//screen/userinput");
                const bool has_active_userinput = std::any_of(
                    userinputs.begin(), userinputs.end(),
                    [&](const pugi::xpath_node &userinput)
                    {
                        return matches_revision(userinput.node(), init_system_);
                    });
                if (has_active_userinput)
                    installation_sections.push_back(candidate);
            }

            if (installation_sections.empty())
            {
                for (pugi::xpath_node candidate :
                     section.select_nodes(".//*[@role='installation']"))
                {
                    if (matches_revision(candidate.node(), init_system_))
                        installation_sections.push_back(candidate.node());
                }
            }
        }
        else
        {
            for (pugi::xpath_node candidate :
                 section.select_nodes(".//*[@role='installation']"))
            {
                if (matches_revision(candidate.node(), init_system_))
                    installation_sections.push_back(candidate.node());
            }
        }
        if (installation_sections.empty())
        {
            for (pugi::xml_node candidate : section.children())
            {
                if (!is_section_element(candidate.name()) ||
                    candidate.attribute("role") ||
                    !matches_revision(candidate, init_system_))
                    continue;
                std::string title;
                collect_text_recursive(candidate.child("title"), init_system_, title);
                if (title.starts_with("Installation") || title.starts_with("Installing"))
                {
                    installation_sections.push_back(candidate);
                    break;
                }
            }
        }

        auto collect_steps = [&](const pugi::xml_node &scope, const std::string &command_prefix)
        {
            std::vector<BuildStep> steps;
            for (pugi::xpath_node uinput : scope.select_nodes(".//screen/userinput"))
            {
                pugi::xml_node ui_node = uinput.node();
                if (!matches_revision(ui_node, init_system_))
                {
                    continue;
                }
                if (std::string_view(ui_node.parent().attribute("role").as_string()) == "nodump" ||
                    std::string_view(ui_node.attribute("role").as_string()) == "nodump")
                {
                    continue;
                }

                BuildStep step;
                step.role = map_remap_to_role(ui_node.attribute("remap").as_string());
                step.allow_failure = (step.role == CommandRole::Test);

                std::string cmd_block = render_userinput_commands(
                    ui_node, init_system_, paper_size_);
                replace_all(
                    cmd_block, "<paper_size>",
                    paper_size_.empty() ? "A4" : paper_size_);
                replace_all(cmd_block, "<PREFIX>", "/usr");
                if (const auto unexpanded = find_unexpanded_entity(cmd_block))
                {
                    throw std::runtime_error(
                        "Unexpanded XML entity '" + *unexpanded +
                        "' in build command for " + node.node_id + ".");
                }

                // A bare "grep ... *.log" only inspects test-suite logs (for
                // example "grep -A9 summary *make_check.log" in the Xorg
                // pages). Before any test ran it exits non-zero, so treat it
                // as an optional, failure-tolerant test step.
                {
                    static const std::regex test_log_inspection(
                        R"(^\s*grep\s[^\n|;&]*\.log\s*$)");
                    const std::size_t first_word = cmd_block.find_first_not_of(" \t\n\v\f\r");
                    if (first_word != std::string::npos &&
                        cmd_block.compare(first_word, 4, "grep") == 0 &&
                        std::regex_match(cmd_block, test_log_inspection))
                    {
                        step.role = CommandRole::Test;
                        step.allow_failure = true;
                    }
                }
                if (!cmd_block.empty())
                {
                    step.commands.push_back(command_prefix + std::move(cmd_block));
                    steps.push_back(std::move(step));
                }
            }
            return steps;
        };

        std::string download_directory;
        std::vector<BuildStep> download_steps;
        if (download_sect)
        {
            static const std::regex download_directory_pattern(
                R"(mkdir(?:\s+-[[:alpha:]]+)*\s+([[:alnum:]_.-]+)\s*&&\s*cd\s+\1\b)");
            std::string download_commands;
            for (pugi::xpath_node uinput : download_sect.select_nodes(".//screen/userinput"))
            {
                pugi::xml_node ui_node = uinput.node();
                if (!matches_revision(ui_node, init_system_))
                    continue;
                collect_text_recursive(ui_node, init_system_, download_commands);
                download_commands.push_back('\n');
            }
            std::smatch match;
            if (std::regex_search(download_commands, match, download_directory_pattern))
                download_directory = match[1].str();

            download_steps = collect_steps(download_sect, "");
            strip_noninteractive_wrappers(download_steps);
        }

        std::vector<BuildStep> installation_steps;
        if (!installation_sections.empty() || !pkg_sect)
        {
            const std::string command_prefix =
                download_directory.empty() ? "" : "cd /sources/" + download_directory + " &&\n";
            if (installation_sections.empty())
                installation_sections.push_back(section);
            for (const pugi::xml_node &installation_section : installation_sections)
            {
                std::vector<BuildStep> steps =
                    collect_steps(installation_section, command_prefix);
                installation_steps.insert(
                    installation_steps.end(),
                    std::make_move_iterator(steps.begin()),
                    std::make_move_iterator(steps.end()));
            }
            strip_noninteractive_wrappers(installation_steps);
        }

        // ------------------------------------------------------------------
        // Grouped pages: one page that builds many packages in a loop (Xorg
        // Libraries/Applications/Fonts/Legacy, XCB Utilities, KDE Frameworks,
        // Plasma, GStreamer, Vulkan-SDK, ...). Each loop is split into one
        // resumable, individually selectable step per member package.
        // ------------------------------------------------------------------
        std::vector<GroupedPackageList> package_lists;
        for (const auto *steps : {&download_steps, &installation_steps})
        {
            for (const BuildStep &step : *steps)
            {
                for (const std::string &command : step.commands)
                {
                    for (GroupedPackageList &list : parse_package_lists(command))
                        package_lists.push_back(std::move(list));
                }
            }
        }
        std::string download_commands_text;
        for (const BuildStep &step : download_steps)
        {
            for (const std::string &command : step.commands)
                download_commands_text += command + "\n";
        }
        std::string download_base_url = find_download_base_url(download_commands_text);
        if (download_base_url.empty() && pkg_sect)
        {
            for (pugi::xpath_node link :
                 pkg_sect.select_nodes(".//itemizedlist/listitem/para/ulink"))
            {
                pugi::xml_node ulink = link.node();
                if (!matches_revision(ulink, init_system_) ||
                    is_in_admonition(ulink, pkg_sect))
                    continue;
                const std::string url = ulink.attribute("url").as_string();
                if (url.ends_with('/'))
                {
                    download_base_url = url;
                    break;
                }
            }
        }

        std::vector<GroupLoop> loops;
        for (std::size_t index = 0; index < installation_steps.size(); ++index)
        {
            if (installation_steps[index].commands.size() != 1)
                continue;
            if (std::optional<GroupLoop> loop = detect_group_loop(
                    installation_steps[index].commands.front(), package_lists,
                    node.artifacts))
            {
                loop->step_index = index;
                loops.push_back(std::move(*loop));
            }
        }
        const bool contiguous_loops =
            !loops.empty() &&
            loops.back().step_index - loops.front().step_index + 1 == loops.size();

        if (contiguous_loops)
        {
            for (size_t i = 0; i < download_steps.size(); ++i)
            {
                download_steps[i].resume_unit = "download:" + std::to_string(i);
                node.steps.push_back(std::move(download_steps[i]));
            }
            for (size_t i = 0; i < loops.front().step_index; ++i)
            {
                installation_steps[i].resume_unit = "setup:" + std::to_string(i);
                node.steps.push_back(std::move(installation_steps[i]));
            }
            for (size_t phase = 0; phase < loops.size(); ++phase)
            {
                const GroupLoop &loop = loops[phase];
                const BuildStep &template_step = installation_steps[loop.step_index];
                for (const GroupLoopItem &item : loop.items)
                {
                    BuildStep package_step;
                    package_step.role = template_step.role;
                    package_step.allow_failure = template_step.allow_failure;
                    package_step.resume_unit =
                        "package:" + item.unit +
                        (phase == 0 ? "" : ":phase-" + std::to_string(phase + 1));
                    package_step.commands.push_back(
                        render_group_loop_item(template_step.commands.front(), loop, item));
                    node.steps.push_back(std::move(package_step));
                }
            }

            // Source artifacts for list-based members; files already known
            // from the package overview keep their recorded checksums.
            std::unordered_set<std::string> known_files;
            for (const SourceArtifact &artifact : node.artifacts)
                known_files.insert(artifact.filename);
            for (const GroupLoop &loop : loops)
            {
                for (const GroupLoopItem &item : loop.items)
                {
                    if (item.list_path.empty())
                        continue;
                    const std::string filename =
                        item.list_path.substr(item.list_path.rfind('/') + 1);
                    if (!known_files.insert(filename).second)
                        continue;
                    SourceArtifact artifact;
                    artifact.filename = filename;
                    if (!download_base_url.empty())
                        artifact.url = download_base_url + item.url_path;
                    if (!item.md5.empty())
                    {
                        artifact.hash_algo = "md5";
                        artifact.checksum = item.md5;
                    }
                    node.artifacts.push_back(std::move(artifact));
                }
            }

            for (size_t i = loops.back().step_index + 1; i < installation_steps.size(); ++i)
            {
                installation_steps[i].resume_unit = "finish:" + std::to_string(i);
                node.steps.push_back(std::move(installation_steps[i]));
            }
        }
        else
        {
            node.steps.insert(node.steps.end(),
                              std::make_move_iterator(download_steps.begin()),
                              std::make_move_iterator(download_steps.end()));
            node.steps.insert(node.steps.end(),
                              std::make_move_iterator(installation_steps.begin()),
                              std::make_move_iterator(installation_steps.end()));
        }

        std::erase_if(
            node.artifacts,
            [](const SourceArtifact &artifact)
            {
                return artifact.filename.empty() && artifact.url.empty();
            });
        // Boot scripts / systemd units installed from the shared BLFS tarball
        // inside the package's configuration text (no own subsection id),
        // e.g. "make install-kea-dhcpd" next to a link to the units page.
        // Subsections with an id are merged by load_book_directory().
        if (pkg_sect && !node.steps.empty())
        {
            static const std::regex unit_command(
                R"(^\s*(make\s+install-[A-Za-z0-9_.+-]+|systemctl\s+(--global\s+)?enable\b[^\n]*)\s*$)");
            std::vector<pugi::xml_node> scanned_parents;
            for (pugi::xpath_node match : section.select_nodes(".//xref[@linkend] | .//ulink[@url]"))
            {
                const pugi::xml_node xref = match.node();
                const std::string page = init_script_page_of(xref);
                if (page.empty())
                    continue;
                pugi::xml_node parent = xref.parent();
                bool active = true;
                while (parent && parent != section && !is_section_element(parent.name()))
                {
                    active = active && matches_revision(parent, init_system_);
                    parent = parent.parent();
                }
                if (!active || !matches_revision(xref, init_system_) || !parent ||
                    parent == section || !matches_revision(parent, init_system_) ||
                    parent.attribute("id") ||
                    std::string_view(parent.attribute("role").as_string()) == "installation" ||
                    std::find(scanned_parents.begin(), scanned_parents.end(), parent) !=
                        scanned_parents.end())
                    continue;
                scanned_parents.push_back(parent);
                for (pugi::xml_node child : parent.children("screen"))
                {
                    const pugi::xml_node userinput = child.child("userinput");
                    if (!userinput || !matches_revision(child, init_system_) ||
                        !matches_revision(userinput, init_system_) ||
                        std::string_view(child.attribute("role").as_string()) == "nodump")
                        continue;
                    std::string command = trim_text(
                        render_userinput_commands(userinput, init_system_, paper_size_));
                    if (!std::regex_match(command, unit_command))
                        continue;
                    BuildStep step;
                    step.role = CommandRole::PostInstall;
                    step.commands.push_back(std::move(command));
                    step.resume_unit = "init:" + page;
                    node.steps.push_back(std::move(step));
                }
            }
        }
        node.buildable = !node.steps.empty();
        return node;
    }

    /// @brief Loads and parses package content from a book directory.
    ///
    /// @param book_root Root directory of the checked-out book.
    /// @return Parsed package and build-section nodes.
    /// @throws std::runtime_error If a required XML file cannot be opened or parsed.
    std::vector<PackageNode> BookLoader::load_book_directory(
        const std::filesystem::path &book_root) const
    {
        std::vector<PackageNode> results;

        if (!std::filesystem::exists(book_root))
            return results;

        EntityResolver entities;
        entities.set_init_system(init_system_);
        entities.load_book_entities(book_root);
        std::unordered_set<std::string> known_node_ids;

        const auto load_file = [&](const OrderedBookFile &file,
                                   const EntityResolver &file_entities,
                                   const std::string &page_xml)
        {
            const std::filesystem::path &path = file.path;
            const std::vector<std::string> &menu_path = file.menu_path;
            const std::string expanded =
                expand_installation_xincludes(page_xml, path, file_entities);

            const std::filesystem::path canonical_root =
                std::filesystem::weakly_canonical(book_root);
            const std::filesystem::path canonical_path =
                std::filesystem::weakly_canonical(path);
            const std::string relative = canonical_path.lexically_relative(canonical_root).generic_string();
            const std::filesystem::path relative_path(relative);
            ExecContext ctx = policy_->default_context(relative_path);

            std::optional<std::size_t> file_package_index;
            if (auto pkg = parse_package_xml(expanded, ctx))
            {
                if (!menu_path.empty())
                    pkg->menu_path = menu_path;
                if (!policy_->is_buildable(relative_path))
                {
                    pkg->steps.clear();
                    pkg->buildable = false;
                }
                known_node_ids.insert(pkg->node_id);
                if (pkg->buildable && pkg->auto_schedule)
                    file_package_index = results.size();
                results.push_back(std::move(*pkg));
            }

            pugi::xml_document catalog_doc;
            if (catalog_doc.load_string(expanded.c_str()))
            {
                const std::string prefix = policy_->node_prefix();
                for (pugi::xpath_node id_node : catalog_doc.select_nodes("//*[@id]"))
                {
                    const pugi::xml_node node = id_node.node();
                    if (!matches_revision(node, init_system_))
                        continue;
                    const std::string id = node.attribute("id").as_string();
                    if (id.empty())
                        continue;
                    const std::string node_id = prefix + id;
                    if (known_node_ids.count(node_id))
                        continue;

                    std::optional<PackageNode> section;
                    if (is_section_element(node.name()))
                    {
                        std::ostringstream serialized;
                        bool included_installation = false;
                        if (std::string_view(node.attribute("role").as_string()) == "package")
                        {
                            pugi::xml_document combined_doc;
                            pugi::xml_node combined_section =
                                combined_doc.append_child("sect1");
                            combined_section.append_attribute("id") = id.c_str();
                            if (pugi::xml_node title = node.child("title"))
                                combined_section.append_copy(title);
                            combined_section.append_copy(node);
                            for (pugi::xml_node sibling = node.parent().first_child(); sibling;
                                 sibling = sibling.next_sibling())
                            {
                                if (sibling != node &&
                                    std::string_view(sibling.attribute("role").as_string()) ==
                                        "installation" &&
                                    matches_revision(sibling, init_system_))
                                {
                                    combined_section.append_copy(sibling);
                                    included_installation = true;
                                }
                            }
                            if (included_installation)
                                combined_doc.save(serialized, "", pugi::format_raw);
                        }
                        if (!included_installation)
                            node.print(serialized, "", pugi::format_raw);
                        section = parse_package_xml(serialized.str(), ctx);
                        if (section && !menu_path.empty())
                            section->menu_path = menu_path;
                    }

                    std::string init_source_page;
                    if (section && file_package_index && section->buildable &&
                        !section->steps.empty() && is_section_element(node.name()) &&
                        is_init_script_section(node, init_system_, init_source_page))
                    {
                        // A package's "Systemd Unit" / "Boot Script" subsection
                        // is part of installing that package, not a separate menu
                        // entry: append it to the package instead.
                        for (BuildStep &step : section->steps)
                        {
                            step.resume_unit = "init:" + init_source_page;
                            results[*file_package_index].steps.push_back(std::move(step));
                        }
                        section->steps.clear();
                        section->buildable = false;
                        section->auto_schedule = false;
                    }
                    if (section)
                    {
                        if (!policy_->is_buildable(relative_path))
                        {
                            section->steps.clear();
                            section->buildable = false;
                        }
                        known_node_ids.insert(section->node_id);
                        results.push_back(std::move(*section));
                        continue;
                    }

                    known_node_ids.insert(node_id);
                    PackageNode reference;
                    reference.node_id = node_id;
                    reference.xml_id = id;
                    reference.name = id;
                    reference.book = policy_->book_source();
                    reference.buildable = false;
                    reference.auto_schedule = false;
                    results.push_back(std::move(reference));
                }
            }
        };
        visit_book_files(book_root, entities, init_system_, load_file);

        std::unordered_map<std::string, SourceArtifact> init_script_tarballs;
        for (const PackageNode &candidate : results)
        {
            if (!is_init_script_package_id(candidate.xml_id))
                continue;
            const auto tarball = std::find_if(
                candidate.artifacts.begin(), candidate.artifacts.end(),
                [](const SourceArtifact &artifact)
                { return !artifact.is_patch && !artifact.filename.empty(); });
            if (tarball != candidate.artifacts.end())
                init_script_tarballs.emplace(candidate.xml_id, *tarball);
        }
        // GLFS/SLFS link BLFS' pages instead of carrying their own; build the
        // tarball location from the version entity the book does define.
        for (const auto &[page, entity, url_root, stem] :
             std::array<std::array<std::string, 4>, 2>{{
                 {"bootscripts", "blfs-bootscripts-version",
                  "https://anduin.linuxfromscratch.org/BLFS/blfs-bootscripts/",
                  "blfs-bootscripts-"},
                 {"systemd-units", "systemd-units-version",
                  "https://www.linuxfromscratch.org/blfs/downloads/systemd/",
                  "blfs-systemd-units-"}}})
        {
            if (init_script_tarballs.count(page))
                continue;
            const std::string reference = "&" + entity + ";";
            const std::string version = entities.expand(reference);
            if (version == reference || version.empty())
                continue;
            SourceArtifact artifact;
            artifact.filename = stem + version + ".tar.xz";
            artifact.url = url_root + artifact.filename;
            init_script_tarballs.emplace(page, std::move(artifact));
        }
        const std::string default_init_page =
            init_system_ == "systemd" ? "systemd-units" : "bootscripts";
        for (PackageNode &package : results)
        {
            // Configuration pages without any source of their own (e.g. BLFS'
            // git server setup) run "make install-<unit>" straight from the
            // init-script tarball; treat those commands as init steps too.
            const bool has_own_source = std::any_of(
                package.artifacts.begin(), package.artifacts.end(),
                [](const SourceArtifact &artifact) { return !artifact.is_patch; });
            if (package.buildable && !has_own_source &&
                !is_init_script_package_id(package.xml_id))
            {
                static const std::regex bare_make_install(R"(^\s*make\s+install-\S+\s*$)");
                static const std::regex bare_service_control(
                    R"(^\s*(/etc/rc\.d/init\.d/\S+|systemctl|service)\s+(start|restart|reload|stop|try-restart)\s+\S+\s*$)");
                const bool has_init_install = std::any_of(
                    package.steps.begin(), package.steps.end(),
                    [](const BuildStep &step)
                    {
                        return step.commands.size() == 1 &&
                               std::regex_search(step.commands.front(), bare_make_install);
                    });
                for (BuildStep &step : package.steps)
                {
                    if (has_init_install && step.resume_unit.empty() &&
                        step.commands.size() == 1 &&
                        (std::regex_search(step.commands.front(), bare_make_install) ||
                         std::regex_search(step.commands.front(), bare_service_control)))
                        step.resume_unit = "init:" + default_init_page;
                }
            }
            const bool has_resume_units = std::any_of(
                package.steps.begin(), package.steps.end(),
                [](const BuildStep &step)
                {
                    return !step.resume_unit.empty() && !step.resume_unit.starts_with("init:");
                });
            // Starting, stopping, or reloading a service only makes sense on
            // the running target system, never inside the build sandbox.
            static const std::regex service_control(
                R"((^|\n|&&|;)\s*(/etc/rc\.d/init\.d/\S+|systemctl|service|rc-service)\s+(\S+\s+)?(start|restart|reload|stop|try-restart)\b)");
            std::erase_if(package.steps, [](const BuildStep &step)
            {
                return step.resume_unit.starts_with("init:") &&
                       std::any_of(step.commands.begin(), step.commands.end(),
                                   [](const std::string &command)
                                   { return std::regex_search(command, service_control); });
            });
            for (std::size_t index = 0; index < package.steps.size(); ++index)
            {
                BuildStep &step = package.steps[index];
                if (!step.resume_unit.starts_with("init:"))
                    continue;
                const auto tarball = init_script_tarballs.find(step.resume_unit.substr(5));
                bool uses_tarball = false;
                for (std::string &command : step.commands)
                {
                    static const std::regex make_install(R"((^|\n)\s*make\s+install-)");
                    if (tarball != init_script_tarballs.end() &&
                        std::regex_search(command, make_install))
                    {
                        command = wrap_init_script_command(command, tarball->second.filename);
                        uses_tarball = true;
                    }
                }
                const bool only_enables = std::all_of(
                    step.commands.begin(), step.commands.end(),
                    [](const std::string &command)
                    { return trim_text(command).starts_with("systemctl "); });
                step.role = CommandRole::PostInstall;
                // Enabling a service is a convenience; never fail the package on it.
                step.allow_failure = step.allow_failure || only_enables;
                step.resume_unit =
                    has_resume_units ? "finish:init-" + std::to_string(index) : std::string();
                if (uses_tarball &&
                    std::none_of(package.artifacts.begin(), package.artifacts.end(),
                                 [&](const SourceArtifact &artifact)
                                 { return artifact.filename == tarball->second.filename; }))
                    package.artifacts.push_back(tarball->second);
            }
        }

        if (policy_->uses_material_artifact_pages())
            merge_material_artifacts(results, book_root, entities, init_system_);

        std::unordered_map<std::string, const PackageNode *> nodes_by_id;
        for (const auto &node : results)
            nodes_by_id.emplace(node.node_id, &node);

        const std::string book_prefix = policy_->node_prefix();
        for (auto &node : results)
        {
            for (const auto &dependency_section : node.dependency_sections)
            {
                const std::string node_id =
                    dependency_section.find(':') == std::string::npos
                        ? book_prefix + dependency_section
                        : dependency_section;
                const auto section = nodes_by_id.find(node_id);
                if (section == nodes_by_id.end() || section->second->buildable)
                    continue;

                const auto &section_dependencies = section->second->dependencies;
                if (section_dependencies.required.empty() &&
                    section_dependencies.recommended.empty() &&
                    section_dependencies.optional.empty() &&
                    section_dependencies.runtime_required.empty() &&
                    section_dependencies.runtime_recommended.empty() &&
                    section_dependencies.runtime_optional.empty())
                    continue;

                const auto append = [](std::vector<std::string> &destination,
                                       const std::vector<std::string> &source)
                {
                    destination.insert(destination.end(), source.begin(), source.end());
                };
                append(node.dependencies.runtime_required,
                       section_dependencies.runtime_required);
                append(node.dependencies.runtime_recommended,
                       section_dependencies.runtime_recommended);
                append(node.dependencies.runtime_optional,
                       section_dependencies.runtime_optional);

                node.dependencies.required.insert(
                    node.dependencies.required.end(),
                    section_dependencies.required.begin(),
                    section_dependencies.required.end());
                node.dependencies.recommended.insert(
                    node.dependencies.recommended.end(),
                    section_dependencies.recommended.begin(),
                    section_dependencies.recommended.end());
                node.dependencies.optional.insert(
                    node.dependencies.optional.end(),
                    section_dependencies.optional.begin(),
                    section_dependencies.optional.end());
            }
            node.dependency_sections.clear();
        }
        return results;
    }

    std::vector<core::PackageNode> BookLoader::load_custom_packages(
        const std::filesystem::path &toml_path)
    {
        std::vector<core::PackageNode> nodes;
        if (toml_path.empty())
            return nodes;
        if (!std::filesystem::exists(toml_path))
            throw std::runtime_error(
                "Custom packages file not found: " + toml_path.string());

        toml::table root;
        try
        {
            root = toml::parse_file(toml_path.string());
        }
        catch (const toml::parse_error &err)
        {
            throw std::runtime_error(
                "Failed to parse custom packages TOML '" + toml_path.string() +
                "': " + std::string(err.description()));
        }

        const toml::array *packages = root["package"].as_array();
        if (!packages)
            return nodes;

        auto read_string_array = [](const toml::table &tbl,
                                    std::string_view key)
        {
            std::vector<std::string> out;
            if (const toml::array *arr = tbl[key].as_array())
            {
                for (const toml::node &elem : *arr)
                {
                    if (const auto s = elem.value<std::string>())
                        out.push_back(*s);
                }
            }
            return out;
        };

        for (const toml::node &item : *packages)
        {
            const toml::table *tbl = item.as_table();
            if (!tbl)
                throw std::runtime_error(
                    "Invalid [[package]] entry in " + toml_path.string());

            const auto id = (*tbl)["id"].value<std::string>();
            if (!id || id->empty())
                throw std::runtime_error(
                    "Custom [[package]] entry missing required 'id' in " +
                    toml_path.string());

            const std::vector<std::string> commands =
                read_string_array(*tbl, "commands");
            if (commands.empty())
                throw std::runtime_error(
                    "Custom package '" + *id +
                    "' missing required non-empty 'commands' array");

            core::PackageNode node;
            node.xml_id = *id;
            node.node_id = "custom:" + *id;
            node.book = core::BookSource::Custom;
            node.buildable = true;
            node.auto_schedule = false;
            node.name = (*tbl)["name"].value_or(*id);
            node.version = (*tbl)["version"].value_or(std::string{});

            const std::string ctx_str =
                (*tbl)["context"].value_or(std::string("chroot_root"));
            if (ctx_str == "chroot_root")
                node.context = core::ExecContext::ChrootRoot;
            else if (ctx_str == "chroot_unprivileged")
                node.context = core::ExecContext::ChrootUnprivileged;
            else if (ctx_str == "host_cross_user")
                node.context = core::ExecContext::HostCrossUser;
            else
                throw std::runtime_error(
                    "Invalid context '" + ctx_str + "' for custom package '" +
                    *id + "'");

            node.menu_path = read_string_array(*tbl, "menu_path");
            if (node.menu_path.empty())
                node.menu_path = {"Custom"};

            node.dependencies.required = read_string_array(*tbl, "required");
            node.dependencies.recommended =
                read_string_array(*tbl, "recommended");
            node.dependencies.optional = read_string_array(*tbl, "optional");
            node.dependencies.runtime_required = read_string_array(*tbl, "runtime");
            node.estimated_sbu = (*tbl)["estimated_sbu"].value_or(0.0);
            node.estimated_disk_mb = (*tbl)["estimated_disk_mb"].value_or(0.0);

            if (const toml::array *arts = (*tbl)["artifacts"].as_array())
            {
                for (const toml::node &art_node : *arts)
                {
                    const toml::table *art_tbl = art_node.as_table();
                    if (!art_tbl)
                        continue;
                    core::SourceArtifact art;
                    art.url = (*art_tbl)["url"].value_or(std::string{});
                    art.filename =
                        (*art_tbl)["filename"].value_or(std::string{});
                    art.hash_algo =
                        (*art_tbl)["hash_algo"].value_or(std::string{});
                    art.checksum =
                        (*art_tbl)["checksum"].value_or(std::string{});
                    art.is_patch = (*art_tbl)["is_patch"].value_or(false);
                    node.artifacts.push_back(std::move(art));
                }
            }

            core::BuildStep step;
            step.role = core::CommandRole::Build;
            step.commands = commands;
            node.steps.push_back(std::move(step));
            nodes.push_back(std::move(node));
        }

        return nodes;
    }
} // namespace alfs::parser
