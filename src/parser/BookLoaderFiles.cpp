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
using BookArtifactHelpers::normalize_name;
using BookArtifactHelpers::trim_text;
using CommandMarkup::expand_replaceable_placeholder;
using CommandMarkup::installs_init_unit;
using CommandMarkup::needs_running_system;
using CommandMarkup::PlaceholderValues;
using CommandMarkup::prompts_for_password;
using CommandMarkup::screen_command_role;
using CommandMarkup::skips_screen;
using CommandMarkup::unresolved_placeholders;
using CommandMarkup::user_placeholders;
using CommandMarkup::writes_user_home;
using DocBookXml::collect_text_recursive;
using DocBookXml::expand_installation_xincludes;
using DocBookXml::is_admonition_element;
using DocBookXml::is_in_admonition;
using DocBookXml::matches_revision;
} // namespace
using namespace detail;

namespace
{
/// @brief Reads a whole book XML file.
///
/// @param path XML file to read.
/// @return File contents.
/// @throws std::runtime_error If the file cannot be opened.
std::string read_book_file(const std::filesystem::path &path)
{
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Unable to open book XML file '" + path.string() + "'.");
    std::stringstream source;
    source << input.rdbuf();
    return source.str();
}
} // namespace

namespace detail
{
void visit_book_files(const std::filesystem::path &book_root, const EntityResolver &book_entities,
                      std::string_view init_system, const BookFileVisitor &visitor,
                      const EntityResolver *book_value_entities,
                      const std::vector<std::string> &book_value_pages)
{
    namespace fs = std::filesystem;
    // Picks the entities of one file: the book's own for pages kept at book values.
    const auto entities_for = [&](const std::string &raw_xml) -> const EntityResolver &
    {
        if (book_value_entities != nullptr)
        {
            for (const std::string &page : book_value_pages)
            {
                if (raw_xml.find("id=\"" + page + "\"") != std::string::npos)
                    return *book_value_entities;
            }
        }
        return book_entities;
    };
    const fs::path canonical_root = fs::weakly_canonical(book_root);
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
            throw std::runtime_error("Unable to open book XML file '" + path.string() + "'.");
        if (!visited.insert(canonical).second)
            return;

        const fs::path relative = canonical.lexically_relative(canonical_root);
        if (relative.empty() || *relative.begin() == "..")
        {
            return;
        }
        const std::string raw_xml = read_book_file(canonical);
        EntityResolver file_entities = entities_for(raw_xml);
        file_entities.load_inline_doctype(raw_xml, canonical.parent_path());
        const std::string expanded_xml = file_entities.expand(raw_xml);
        visitor(OrderedBookFile{.path = canonical, .menu_path = menu_path, .root = {}},
                file_entities, expanded_xml);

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
            collect_text_recursive(doc.document_element().child("title"), init_system, title);
            if (!title.empty() && (include_menu_path.empty() || include_menu_path.back() != title))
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
                collect_text_recursive(doc.document_element().child("title"), init_system, title);
                if (!title.empty() &&
                    (include_menu_path.empty() || include_menu_path.back() != title))
                    include_menu_path.push_back(std::move(title));
            }
        }
        std::function<void(const pugi::xml_node &)> visit_includes = [&](const pugi::xml_node &node)
        {
            for (const pugi::xml_node child : node.children())
            {
                if (std::string_view(child.name()) == "xi:include")
                {
                    const std::string href = child.attribute("href").as_string();
                    const std::string_view xpointer = child.attribute("xpointer").as_string();
                    if (!href.empty() && xpointer.empty() && href.find("://") == std::string::npos)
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
                files.push_back(
                    {.path = fs::weakly_canonical(entry.path()), .menu_path = {}, .root = {}});
            }
        }
        std::sort(files.begin(), files.end(),
                  [](const OrderedBookFile &left, const OrderedBookFile &right)
                  { return left.path < right.path; });
        for (const OrderedBookFile &file : files)
        {
            const std::string raw_xml = read_book_file(file.path);
            EntityResolver file_entities = entities_for(raw_xml);
            file_entities.load_inline_doctype(raw_xml, file.path.parent_path());
            visitor(file, file_entities, file_entities.expand(raw_xml));
        }
    }
}
} // namespace detail

namespace
{
/// @brief Reads the general entity declarations (`<!ENTITY name "value">`) of an entity file.
///
/// @param text Contents of a `.ent` file.
/// @return Names and raw values in file order; parameter and external entities are skipped.
/// @throws None.
std::vector<std::pair<std::string, std::string>> entity_declarations(std::string_view text)
{
    constexpr std::string_view kSpace = " \t\r\n";
    std::vector<std::pair<std::string, std::string>> declarations;
    for (std::size_t start = text.find("<!ENTITY"); start != std::string_view::npos;
         start = text.find("<!ENTITY", start + 8))
    {
        const std::size_t name_start = text.find_first_not_of(kSpace, start + 8);
        if (name_start == std::string_view::npos || text[name_start] == '%')
            continue;
        const std::size_t name_end = text.find_first_of(kSpace, name_start);
        const std::size_t value_start = text.find_first_not_of(kSpace, name_end);
        if (value_start == std::string_view::npos ||
            (text[value_start] != '"' && text[value_start] != '\''))
            continue;
        const std::size_t value_end = text.find(text[value_start], value_start + 1);
        if (value_end == std::string_view::npos)
            break;
        declarations.emplace_back(text.substr(name_start, name_end - name_start),
                                  text.substr(value_start + 1, value_end - value_start - 1));
    }
    return declarations;
}

/// @brief Lists the files with @p extension under an overlay directory, sorted.
///
/// @details Subdirectories that may not be opened are skipped
/// (`skip_permission_denied`), like the plan's overlay hash does; any other
/// error names the path it happened at.
///
/// @param directory Directory searched recursively.
/// @param extension Extension such as `.xml`.
/// @return Canonical paths.
/// @throws std::runtime_error If the directory or one of its entries cannot be read.
std::vector<std::filesystem::path> files_with_extension(const std::filesystem::path &directory,
                                                        std::string_view extension)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    std::error_code error;
    fs::recursive_directory_iterator entry(directory, fs::directory_options::skip_permission_denied,
                                           error);
    fs::path last = directory;
    for (; !error && entry != fs::recursive_directory_iterator(); entry.increment(error))
    {
        last = entry->path();
        if (last.extension() == extension && entry->is_regular_file(error))
            files.push_back(fs::weakly_canonical(last, error));
        if (error)
            break;
    }
    if (error)
        throw std::runtime_error("Unable to read BLFS overlay entry " + last.string() + ": " +
                                 error.message());
    std::ranges::sort(files);
    return files;
}
} // namespace

namespace detail
{
std::map<std::string, std::string>
overlay_entities(const std::vector<std::filesystem::path> &overlay_dirs,
                 const std::filesystem::path &book_root, std::string_view init_system)
{
    std::map<std::string, std::string> values;
    if (overlay_dirs.empty())
        return values;
    EntityResolver book_entities;
    book_entities.set_init_system(init_system);
    book_entities.load_book_entities(book_root);
    for (const std::filesystem::path &directory : overlay_dirs)
    {
        for (const std::filesystem::path &file : files_with_extension(directory, ".ent"))
        {
            for (const auto &[name, raw] : entity_declarations(read_book_file(file)))
            {
                std::string value = book_entities.expand(raw);
                book_entities.pin_entity(name, value);
                values.insert_or_assign(name, std::move(value));
            }
        }
    }
    return values;
}

std::string page_section_id(std::string_view xml)
{
    const std::size_t tag = xml.find("<sect1");
    if (tag == std::string_view::npos)
        return {};
    const std::size_t tag_end = xml.find('>', tag);
    const std::string_view element = xml.substr(tag, tag_end - tag);
    for (const std::string_view key : {std::string_view(" id=\""), std::string_view(" id='")})
    {
        const std::size_t start = element.find(key);
        if (start == std::string_view::npos)
            continue;
        const std::size_t end = element.find(key.back(), start + key.size());
        if (end != std::string_view::npos)
            return std::string(element.substr(start + key.size(), end - start - key.size()));
    }
    return {};
}

std::vector<OverlayPage> read_overlay_pages(const std::vector<std::filesystem::path> &overlay_dirs)
{
    std::vector<OverlayPage> pages;
    for (const std::filesystem::path &directory : overlay_dirs)
    {
        if (!std::filesystem::is_directory(directory))
            throw std::runtime_error("[books].blfs_overlay directory '" + directory.string() +
                                     "' does not exist");
        const std::filesystem::path root = std::filesystem::weakly_canonical(directory);
        for (const std::filesystem::path &file : files_with_extension(directory, ".xml"))
        {
            OverlayPage page{.path = file, .root = root, .raw_xml = read_book_file(file), .id = {}};
            page.id = page_section_id(page.raw_xml);
            pages.push_back(std::move(page));
        }
    }
    return pages;
}

std::vector<std::string>
overlay_menu_path(const OverlayPage &page,
                  const std::map<std::filesystem::path, std::vector<std::string>> &book_menus)
{
    const std::filesystem::path directory = page.path.parent_path().lexically_relative(page.root);
    if (const auto known = book_menus.find(directory);
        known != book_menus.end() && !known->second.empty())
        return known->second;
    std::vector<std::string> menu_path{"Overlay"};
    for (const std::filesystem::path &part : directory)
    {
        if (part != ".")
            menu_path.push_back(part.string());
    }
    return menu_path;
}
} // namespace detail

} // namespace alfs::parser
