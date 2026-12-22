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
#include <format>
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
using book_artifact_helpers::normalize_name;
using book_artifact_helpers::trim_text;
using docbook_xml::collect_text_recursive;
using docbook_xml::is_in_admonition;
using docbook_xml::matches_revision;
} // namespace
using namespace detail;

namespace
{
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
    static constexpr auto kExtensions = std::to_array<std::string_view>(
        {".tar.xz", ".tar.gz", ".tar.bz2", ".tar.zst", ".tgz", ".tar", ".zip", ".xz", ".gz", ".bz2",
         ".patch", ".diff", ".pdf"});
    return std::ranges::any_of(kExtensions, [filename](std::string_view extension)
                               { return filename.ends_with(extension); });
}

/// @brief Tests whether one trimmed command line is an interactive shell wrapper.
///
/// @param line Command line to inspect.
/// @return True for a standalone bash -e or exit command.
/// @throws None.
bool is_noninteractive_wrapper_line(std::string_view line)
{
    const std::string normalized = trim_text(line);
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
} // namespace

namespace detail
{
void strip_noninteractive_wrappers(std::vector<BuildStep> &steps)
{
    for (BuildStep &step : steps)
    {
        for (std::string &command : step.commands)
            strip_noninteractive_wrapper_lines(command);
        std::erase_if(step.commands,
                      [](const std::string &command) { return trim_text(command).empty(); });
    }
    std::erase_if(steps, [](const BuildStep &step) { return step.commands.empty(); });
}

void replace_all(std::string &text, std::string_view search, std::string_view replacement)
{
    size_t position = 0;
    while ((position = text.find(search, position)) != std::string::npos)
    {
        text.replace(position, search.size(), replacement);
        position += replacement.size();
    }
}
} // namespace detail

namespace
{
std::vector<MaterialArtifact> extract_material_artifacts(const pugi::xml_node &document_element,
                                                         std::string_view init_system,
                                                         bool patch_page)
{
    std::vector<MaterialArtifact> materials;
    for (const pugi::xpath_node entry_node : document_element.select_nodes(".//varlistentry"))
    {
        const pugi::xml_node entry = entry_node.node();
        if (!matches_revision(entry, init_system) || is_in_admonition(entry, document_element))
            continue;

        std::string label;
        if (const pugi::xml_node term = entry.child("term"))
        {
            collect_text_recursive(term, init_system, label, true);
            label = trim_text(label);
            const auto separator = label.find(" (");
            if (separator != std::string::npos)
                label.resize(separator);
        }

        std::unordered_set<std::string> seen_urls;
        for (const pugi::xpath_node para_node : entry.select_nodes(".//listitem/para"))
        {
            const pugi::xml_node para = para_node.node();
            if (!matches_revision(para, init_system) || is_in_admonition(para, entry))
                continue;

            std::string paragraph_text;
            collect_text_recursive(para, init_system, paragraph_text, true);
            if (!patch_page && normalize_name(paragraph_text).starts_with("homepage"))
                continue;

            for (const pugi::xpath_node link_node : para.select_nodes(".//ulink"))
            {
                const pugi::xml_node link = link_node.node();
                if (!matches_revision(link, init_system) || is_in_admonition(link, entry))
                    continue;

                SourceArtifact artifact;
                artifact.url = trim_text(link.attribute("url").as_string());
                if (artifact.url.empty() || artifact.url.ends_with('/'))
                    continue;

                const auto query_start = artifact.url.find_first_of("?#");
                const std::string_view url_path(
                    artifact.url.data(),
                    query_start == std::string::npos ? artifact.url.size() : query_start);
                const auto slash = url_path.find_last_of('/');
                artifact.filename = slash == std::string_view::npos
                                        ? std::string(url_path)
                                        : std::string(url_path.substr(slash + 1));
                if (!patch_page && !looks_like_downloadable_file(artifact.filename))
                    continue;
                if (!seen_urls.insert(artifact.url).second)
                    continue;

                artifact.is_patch =
                    !is_source_archive(artifact.filename) &&
                    (patch_page || artifact.filename.find(".patch") != std::string::npos ||
                     normalize_name(label).find("patch") != std::string::npos);

                std::string entry_text;
                collect_text_recursive(entry, init_system, entry_text, true);
                static const std::regex material_sha256_expression(
                    R"(SHA256\s+sum:\s*([a-fA-F0-9]{64}))");
                static const std::regex material_md5_expression(
                    R"(MD5\s+sum:\s*([a-fA-F0-9]{32}))");
                std::smatch checksum_match;
                if (std::regex_search(entry_text, checksum_match, material_sha256_expression))
                {
                    artifact.hash_algo = "sha256";
                    artifact.checksum = checksum_match[1].str();
                }
                else if (std::regex_search(entry_text, checksum_match, material_md5_expression))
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

bool material_matches_node(const MaterialArtifact &material, const PackageNode &node)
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
        return remainder.empty() || (remainder.front() >= '0' && remainder.front() <= '9') ||
               remainder.starts_with("from");
    };
    if (matches_name(name_key))
        return true;

    std::string lowercase_name = node.name;
    std::ranges::transform(lowercase_name, lowercase_name.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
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
void merge_material_artifacts(std::vector<PackageNode> &nodes,
                              const std::filesystem::path &book_root,
                              const EntityResolver &entities, std::string_view init_system)
{
    struct MaterialPage
    {
        const char *filename;
        bool patch_page;
    };

    for (const MaterialPage page :
         {MaterialPage{.filename = "chapter03/packages.xml", .patch_page = false},
          MaterialPage{.filename = "chapter03/patches.xml", .patch_page = true}})
    {
        const std::filesystem::path page_path = book_root / page.filename;
        const std::ifstream input(page_path);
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

        const auto materials =
            extract_material_artifacts(document.document_element(), init_system, page.patch_page);

        for (const MaterialArtifact &material : materials)
        {
            for (PackageNode &node : nodes)
            {
                const bool referenced_by_command =
                    !material.artifact.filename.empty() &&
                    std::ranges::any_of(node.steps,
                                        [&](const BuildStep &step)
                                        {
                                            return std::ranges::any_of(
                                                step.commands,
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
                    references_patch = !label_key.empty() && xml_key == label_key;
                    if (!references_patch)
                        continue;
                }
                else if (!page.patch_page && !material_matches_node(material, node) &&
                         !referenced_by_command)
                {
                    continue;
                }

                const bool already_present =
                    std::ranges::any_of(node.artifacts,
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

/// @brief Tells whether a list entry names a source archive.
/// @param path File name or path.
/// @return True for tar, tgz, and zip archives.
/// @throws None.
bool is_group_member_archive(std::string_view path)
{
    return path.ends_with(".tar.xz") || path.ends_with(".tar.gz") || path.ends_with(".tar.bz2") ||
           path.ends_with(".tar.zst") || path.ends_with(".tar.lz") || path.ends_with(".tgz") ||
           path.ends_with(".zip");
}
} // namespace

namespace detail
{
std::vector<GroupedPackageList> parse_package_lists(const std::string &command)
{
    if (command.find("<<") == std::string::npos)
        return {};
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
            else if (std::regex_match(tokens.front(), md5_token) && tokens.size() == 3 &&
                     tokens[1].ends_with('/'))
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
                entry.raw_line += (index != 0 ? " " : "") + tokens[index];
            list.entries.push_back(std::move(entry));
        }
        if (!list.entries.empty())
            lists.push_back(std::move(list));
        search_from = match[0].second;
    }
    return lists;
}

std::string find_download_base_url(const std::string &commands)
{
    static const std::regex base_option(R"(-B\s+['"]?([^\s'"\\]+))");
    static const std::regex url_variable(R"((?:^|[\s;&])url=['"]?([^\s'"\\]+))");
    std::smatch match;
    std::string url;
    if (std::regex_search(commands, match, base_option) ||
        std::regex_search(commands, match, url_variable))
        url = match[1].str();
    if (!url.empty() && url.find("://") != std::string::npos && !url.ends_with('/'))
        url += '/';
    return url.find("://") == std::string::npos ? std::string() : url;
}
} // namespace detail

namespace
{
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
             expand_braces(std::format("{}{}{}", prefix, word.substr(start, end - start), suffix)))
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

/// @brief Finds the package list a loop reads.
///
/// @details A list whose name the text contains wins, then one whose stem
/// it names ("legacy.md5" generated from "legacy.dat"), then the page's only
/// list.
///
/// @param text Text naming the list, such as a command substitution or a redirect target.
/// @param lists Package lists of the page.
/// @return The list, or null when none fits.
/// @throws std::bad_alloc If a stem cannot be copied.
const GroupedPackageList *find_group_list(const std::string &text,
                                          const std::vector<GroupedPackageList> &lists)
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
}

/// @brief Returns one loop item per entry of a package list.
/// @param list Package list the loop reads.
/// @return The items, in list order.
/// @throws std::bad_alloc If the item list cannot grow.
std::vector<GroupLoopItem> group_list_items(const GroupedPackageList &list)
{
    std::vector<GroupLoopItem> items;
    items.reserve(list.entries.size());
    for (const GroupedPackageEntry &entry : list.entries)
        items.push_back({entry.path, entry.path, entry.url_path, entry.md5, entry.raw_line, {}});
    return items;
}

/// @brief Builds the items of a `for package in <words>` loop.
///
/// @details Brace expressions in the words are expanded. Every word must
/// name a package list entry or an artifact (loop_word_matches()); the first
/// matching list entry gives the item its list path, URL path, and MD5 sum.
///
/// @param words_text The loop's words.
/// @param lists Package lists of the page.
/// @param artifacts Artifacts of the page.
/// @return The loop, or nothing when it has no words or a word names nothing.
/// @throws std::bad_alloc If the item list cannot grow.
std::optional<GroupLoop> for_words_loop(const std::string &words_text,
                                        const std::vector<GroupedPackageList> &lists,
                                        const std::vector<SourceArtifact> &artifacts)
{
    std::istringstream words_stream(words_text);
    std::vector<std::string> words;
    for (std::string word; words_stream >> word;)
    {
        for (std::string &expanded : expand_braces(word))
            words.push_back(std::move(expanded));
    }
    if (words.empty())
        return std::nullopt;
    GroupLoop loop;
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
} // namespace

namespace detail
{
std::optional<GroupLoop> detect_group_loop(const std::string &command,
                                           const std::vector<GroupedPackageList> &lists,
                                           const std::vector<SourceArtifact> &artifacts)
{
    static const std::regex for_list(R"(for\s+package\s+in\s+\$\(([^)]*)\))");
    static const std::regex while_read(R"(while\s+read\b)");
    static const std::regex done_redirect(R"(done\s*<\s*([^\s;&|]+)\s*$)");
    static const std::regex for_words(
        R"((?:^|\n)\s*for\s+package\s+in\s+([^\n;$`()]+?)\s*(?:;\s*do\b|\n\s*do\b))");

    // Every loop form names "package" or "while"; skip the regexes otherwise.
    const bool mentions_package = command.find("package") != std::string::npos;
    GroupLoop loop;
    std::smatch match;
    if (mentions_package && std::regex_search(command, match, for_list))
    {
        const GroupedPackageList *list = find_group_list(match[1].str(), lists);
        if (list == nullptr)
            return std::nullopt;
        loop.kind = GroupLoopKind::ForList;
        loop.items = group_list_items(*list);
        return loop;
    }
    if (command.find("while") != std::string::npos && std::regex_search(command, while_read) &&
        std::regex_search(command, match, done_redirect))
    {
        const GroupedPackageList *list = find_group_list(match[1].str(), lists);
        if (list == nullptr)
            return std::nullopt;
        loop.kind = GroupLoopKind::WhileRead;
        loop.items = group_list_items(*list);
        return loop;
    }
    if (mentions_package && std::regex_search(command, match, for_words))
        return for_words_loop(match[1].str(), lists, artifacts);
    return std::nullopt;
}
} // namespace detail

namespace
{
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
} // namespace

namespace detail
{
std::string render_group_loop_item(const std::string &command, const GroupLoop &loop,
                                   const GroupLoopItem &item)
{
    static const std::regex for_list(R"(for\s+package\s+in\s+\$\([^)]*\))");
    static const std::regex done_redirect(R"(done\s*<\s*[^\s;&|]+\s*$)");
    static const std::regex for_words(
        R"(((?:^|\n)\s*for\s+package\s+in\s+)[^\n;$`()]+?(\s*(?:;\s*do\b|\n\s*do\b)))");
    switch (loop.kind)
    {
    case GroupLoopKind::ForList:
        return std::regex_replace(command, for_list,
                                  "for package in " + single_quote(item.list_path),
                                  std::regex_constants::format_first_only);
    case GroupLoopKind::WhileRead:
        return std::regex_replace(command, done_redirect,
                                  "done <<'ALFS_GROUP_MEMBER'\n" + item.raw_line +
                                      "\nALFS_GROUP_MEMBER",
                                  std::regex_constants::format_first_only);
    case GroupLoopKind::ForWords:
    {
        // Globs must stay unquoted so the shell can expand them.
        const std::string word = item.word.find_first_of("*?[") != std::string::npos
                                     ? item.word
                                     : single_quote(item.word);
        const std::string replacement = "$1" + word + "$2";
        return std::regex_replace(command, for_words, replacement,
                                  std::regex_constants::format_first_only);
    }
    }
    return command;
}

bool is_init_script_package_id(std::string_view xml_id)
{
    return xml_id == "systemd-units" || xml_id == "bootscripts";
}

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

bool is_init_script_section(const pugi::xml_node &section, std::string_view init_system,
                            std::string &source_page)
{
    source_page.clear();
    for (const pugi::xpath_node match : section.select_nodes(".//xref[@linkend] | .//ulink[@url]"))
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
        for (pugi::xml_node current = xref; !current.empty() && current != section.parent();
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
    std::ranges::transform(lowered, lowered.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    static const std::regex unit_title(
        R"(^(systemd units?|boot ?scripts?|init scripts?|systemd units? and boot ?scripts?)$)");
    return std::regex_match(lowered, unit_title);
}

std::string wrap_init_script_command(const std::string &command, const std::string &tarball)
{
    return "_alfs_init_tree=$(mktemp -d /sources/.alfs-init.XXXXXX) &&\n"
           "tar -xf '/sources/" +
           tarball +
           "' -C \"$_alfs_init_tree\" "
           "--strip-components=1 &&\n"
           "( cd \"$_alfs_init_tree\" &&\n" +
           command +
           "\n)\n"
           "_alfs_init_rc=$?\n"
           "rm -rf \"$_alfs_init_tree\"\n"
           "unset _alfs_init_tree\n"
           "[ \"$_alfs_init_rc\" = 0 ]";
}

void merge_material_artifacts_split(std::vector<PackageNode> &nodes,
                                    const std::filesystem::path &book_root,
                                    const EntityResolver &entities,
                                    const EntityResolver *book_value_entities,
                                    const std::vector<std::string> &book_value_pages,
                                    const std::string &init_system)
{
    const auto keeps_book_values = [&](const PackageNode &node)
    {
        return std::ranges::find(book_value_pages, node.xml_id) != book_value_pages.end();
    };
    if (book_value_entities == nullptr || std::ranges::none_of(nodes, keeps_book_values))
    {
        merge_material_artifacts(nodes, book_root, entities, init_system);
        return;
    }
    std::vector<PackageNode> others;
    std::vector<PackageNode> held;
    std::vector<bool> held_at;
    for (PackageNode &node : nodes)
    {
        held_at.push_back(keeps_book_values(node));
        (held_at.back() ? held : others).push_back(std::move(node));
    }
    merge_material_artifacts(others, book_root, entities, init_system);
    merge_material_artifacts(held, book_root, *book_value_entities, init_system);
    nodes.clear();
    auto next_other = others.begin();
    auto next_held = held.begin();
    for (const bool from_held : held_at)
        nodes.push_back(std::move(from_held ? *next_held++ : *next_other++));
}

void apply_artifact_overrides(std::vector<PackageNode> &nodes,
                              const std::vector<SourceArtifact> &replacements,
                              const std::vector<std::string> &book_value_pages)
{
    if (replacements.empty())
        return;
    for (PackageNode &node : nodes)
    {
        if (std::ranges::find(book_value_pages, node.xml_id) != book_value_pages.end())
            continue;
        for (SourceArtifact &artifact : node.artifacts)
        {
            const auto replacement =
                std::ranges::find(replacements, artifact.filename, &SourceArtifact::filename);
            if (replacement == replacements.end())
                continue;
            artifact.url = replacement->url;
            artifact.hash_algo = replacement->hash_algo;
            artifact.checksum = replacement->checksum;
        }
    }
}
} // namespace detail

} // namespace alfs::parser
