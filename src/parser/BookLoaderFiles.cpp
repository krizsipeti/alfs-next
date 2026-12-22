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
    const std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Unable to open book XML file '" + path.string() + "'.");
    std::stringstream source;
    source << input.rdbuf();
    return source.str();
}

/// @brief Returns the menu path of the files a page includes: its own plus its title.
///
/// @details A part or chapter adds its title; a page that includes more
/// than one file adds its title too. A title equal to the last entry is not
/// repeated.
///
/// @param doc The expanded page.
/// @param menu_path Menu path of the page itself.
/// @param init_system Init system used to select revision-specific text.
/// @return Menu path handed to the included files.
/// @throws std::bad_alloc If the path cannot grow.
std::vector<std::string> menu_path_for_includes(const pugi::xml_document &doc,
                                                const std::vector<std::string> &menu_path,
                                                std::string_view init_system)
{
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
        for (const pugi::xml_node child : doc.document_element().children("xi:include"))
        {
            (void)child;
            ++include_count;
        }
        if (include_count > 1)
        {
            std::string title;
            collect_text_recursive(doc.document_element().child("title"), init_system, title);
            if (!title.empty() && (include_menu_path.empty() || include_menu_path.back() != title))
                include_menu_path.push_back(std::move(title));
        }
    }
    return include_menu_path;
}

/// @brief One visit_book_files() call: the book, its entities, and the files visited so far.
class BookFileWalk
{
public:
    /// @brief Prepares the walk of one book.
    ///
    /// @param book_root Book checkout root.
    /// @param book_entities Entities of the book, the base of every page's own.
    /// @param init_system Init system used to select revision-specific text.
    /// @param visitor Receives every page with its entities and expanded text.
    /// @param book_value_entities Entities kept at the book's values, or null.
    /// @param book_value_pages Page ids expanded with @p book_value_entities.
    /// @throws std::filesystem::filesystem_error If the root cannot be made canonical.
    BookFileWalk(const std::filesystem::path &book_root, const EntityResolver &book_entities,
                 std::string_view init_system, const BookFileVisitor &visitor,
                 const EntityResolver *book_value_entities,
                 const std::vector<std::string> &book_value_pages)
        : book_entities_(book_entities)
        , init_system_(init_system)
        , visitor_(visitor)
        , book_value_entities_(book_value_entities)
        , book_value_pages_(book_value_pages)
        , canonical_root_(std::filesystem::weakly_canonical(book_root))
    {
    }

    /// @brief Visits a page and, in document order, the pages it includes.
    ///
    /// @details A file that is not `.xml`, was visited already, or lies
    /// outside the book is skipped.
    ///
    /// @param path Page to visit.
    /// @param menu_path Menu path of the page.
    /// @throws std::runtime_error If a page cannot be opened.
    void visit(const std::filesystem::path &path, const std::vector<std::string> &menu_path)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path canonical = fs::weakly_canonical(path, ec);
        if (path.extension() != ".xml")
        {
            return;
        }
        if (ec || !fs::exists(canonical) || !fs::is_regular_file(canonical))
            throw std::runtime_error("Unable to open book XML file '" + path.string() + "'.");
        if (!visited_.insert(canonical).second)
            return;

        const fs::path relative = canonical.lexically_relative(canonical_root_);
        if (relative.empty() || *relative.begin() == "..")
        {
            return;
        }
        const std::string raw_xml = read_book_file(canonical);
        EntityResolver file_entities = entities_for(raw_xml);
        file_entities.load_inline_doctype(raw_xml, canonical.parent_path());
        const std::string expanded_xml = file_entities.expand(raw_xml);
        visitor_(OrderedBookFile{.path = canonical, .menu_path = menu_path, .root = {}},
                 file_entities, expanded_xml);

        pugi::xml_document doc;
        if (!doc.load_string(expanded_xml.c_str()))
        {
            return;
        }
        const std::vector<std::string> include_menu_path =
            menu_path_for_includes(doc, menu_path, init_system_);
        visit_includes(doc, canonical, include_menu_path);
    }

    /// @brief Visits every `.xml` file below the root in path order (a book without index.xml).
    /// @param book_root Book checkout root.
    /// @throws std::runtime_error If a file cannot be opened.
    void visit_sorted_files(const std::filesystem::path &book_root) const
    {
        namespace fs = std::filesystem;
        std::vector<OrderedBookFile> files;
        for (const auto &entry : fs::recursive_directory_iterator(book_root))
        {
            if (entry.is_regular_file() && entry.path().extension() == ".xml")
            {
                files.push_back(
                    {.path = fs::weakly_canonical(entry.path()), .menu_path = {}, .root = {}});
            }
        }
        std::ranges::sort(files, [](const OrderedBookFile &left, const OrderedBookFile &right)
                          { return left.path < right.path; });
        for (const OrderedBookFile &file : files)
        {
            const std::string raw_xml = read_book_file(file.path);
            EntityResolver file_entities = entities_for(raw_xml);
            file_entities.load_inline_doctype(raw_xml, file.path.parent_path());
            visitor_(file, file_entities, file_entities.expand(raw_xml));
        }
    }

private:
    /// @brief Picks the entities of one file: the book's own for pages kept at book values.
    /// @param raw_xml Unexpanded page text.
    /// @return The entities the page is expanded with.
    /// @throws std::bad_alloc If a search string cannot be built.
    [[nodiscard]] const EntityResolver &entities_for(const std::string &raw_xml) const
    {
        if (book_value_entities_ != nullptr)
        {
            for (const std::string &page : book_value_pages_)
            {
                if (raw_xml.find("id=\"" + page + "\"") != std::string::npos)
                    return *book_value_entities_;
            }
        }
        return book_entities_;
    }

    /// @brief Visits the files a page includes (`xi:include` without `xpointer`), depth first.
    /// @param node Element whose descendants are searched.
    /// @param canonical The including page; relative `href`s start at its directory.
    /// @param include_menu_path Menu path of the included files.
    /// @throws std::runtime_error If an included page cannot be opened.
    void visit_includes(const pugi::xml_node &node, const std::filesystem::path &canonical,
                        const std::vector<std::string> &include_menu_path)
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
                visit_includes(child, canonical, include_menu_path);
            }
        }
    }

    const EntityResolver &book_entities_;
    std::string_view init_system_;
    const BookFileVisitor &visitor_;
    const EntityResolver *book_value_entities_;
    const std::vector<std::string> &book_value_pages_;
    std::filesystem::path canonical_root_;
    std::set<std::filesystem::path> visited_;
};
} // namespace

namespace detail
{
void visit_book_files(const std::filesystem::path &book_root, const EntityResolver &book_entities,
                      std::string_view init_system, const BookFileVisitor &visitor,
                      const EntityResolver *book_value_entities,
                      const std::vector<std::string> &book_value_pages)
{
    namespace fs = std::filesystem;
    BookFileWalk walk(book_root, book_entities, init_system, visitor, book_value_entities,
                      book_value_pages);
    if (fs::exists(book_root / "index.xml"))
    {
        walk.visit(book_root / "index.xml", {});
    }
    else
    {
        walk.visit_sorted_files(book_root);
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
