#include "alfs/parser/DocBookXml.hpp"

#include "alfs/parser/EntityResolver.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser::docbook_xml
{
bool matches_revision(const pugi::xml_node &node, std::string_view init_system)
{
    for (pugi::xml_node current = node; current; current = current.parent())
    {
        const std::string_view revision = current.attribute("revision").as_string();
        if (!revision.empty() && revision != init_system)
            return false;
    }
    return true;
}

bool is_admonition_element(std::string_view name)
{
    return name == "note" || name == "important" || name == "warning" || name == "caution" ||
           name == "tip";
}

bool is_in_admonition(const pugi::xml_node &node, const pugi::xml_node &stop_at)
{
    for (pugi::xml_node current = node; current && current != stop_at; current = current.parent())
    {
        if (is_admonition_element(current.name()))
            return true;
    }
    return false;
}

void collect_text_recursive(const pugi::xml_node &node, std::string_view init_system,
                            std::string &out, bool skip_admonitions)
{
    for (const pugi::xml_node child : node.children())
    {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            out += child.value();
        }
        else if (child.type() == pugi::node_element)
        {
            if (!matches_revision(child, init_system))
                continue;
            if (skip_admonitions && is_admonition_element(child.name()))
                continue;
            collect_text_recursive(child, init_system, out, skip_admonitions);
        }
    }
}

namespace
{
void expand_installation_xincludes_recursive(pugi::xml_node parent,
                                             const std::filesystem::path &source_path,
                                             const EntityResolver &entities,
                                             std::set<std::filesystem::path> &active_includes);

/// @brief Replaces one xi:include element with the document it names.
///
/// @details Includes with an `xpointer`, `parse="text"`, an empty or remote
/// `href` stay as they are. The included document's own includes are expanded first.
///
/// @param parent Parent of @p include.
/// @param include The xi:include element.
/// @param source_path Path of the XML file containing the include.
/// @param entities Entity resolver for included files.
/// @param active_includes Include stack used to detect cycles.
/// @throws std::runtime_error If the include is missing, cyclic, unreadable, or invalid.
void expand_include_node(pugi::xml_node parent, pugi::xml_node include,
                         const std::filesystem::path &source_path, const EntityResolver &entities,
                         std::set<std::filesystem::path> &active_includes)
{
    const std::string href = include.attribute("href").as_string();
    if (href.empty() || !include.attribute("xpointer").empty() ||
        include.attribute("parse").as_string() == std::string_view("text") ||
        href.find("://") != std::string::npos)
    {
        return;
    }
    const std::filesystem::path included_path =
        std::filesystem::weakly_canonical(source_path.parent_path() / href);
    if (!std::filesystem::exists(included_path))
        throw std::runtime_error("Missing XInclude file '" + included_path.string() +
                                 "' referenced from '" + source_path.string() + "'.");
    if (!active_includes.insert(included_path).second)
        throw std::runtime_error("Cyclic XInclude detected for '" + included_path.string() + "'.");
    const std::ifstream included_file(included_path);
    if (!included_file)
        throw std::runtime_error("Failed to read XInclude file '" + included_path.string() + "'.");
    std::stringstream included_content;
    included_content << included_file.rdbuf();
    if (included_file.bad())
        throw std::runtime_error("Failed to read XInclude file '" + included_path.string() + "'.");
    EntityResolver included_entities = entities;
    const std::string raw = included_content.str();
    included_entities.load_inline_doctype(raw, included_path.parent_path());
    pugi::xml_document included_doc;
    const pugi::xml_parse_result result =
        included_doc.load_string(included_entities.expand(raw).c_str());
    if (!result)
        throw std::runtime_error("Failed to parse XInclude file '" + included_path.string() +
                                 "': " + result.description());
    expand_installation_xincludes_recursive(included_doc.document_element(), included_path,
                                            included_entities, active_includes);
    parent.insert_copy_before(included_doc.document_element(), include);
    parent.remove_child(include);
    active_includes.erase(included_path);
}

/// @brief Tells whether an element is an xi:include.
/// @param node Node to inspect.
/// @return True for `xi:include` (or an unprefixed `include`) elements.
/// @throws None.
bool is_include_element(const pugi::xml_node &node)
{
    const std::string_view name = node.name();
    return node.type() == pugi::node_element && (name == "xi:include" || name == "include");
}

/// @brief Expands nested installation xi:include nodes in one XML tree.
/// @param parent Parent node receiving included content.
/// @param source_path Path of the XML file containing the include.
/// @param entities Entity resolver for included files.
/// @param active_includes Include stack used to detect cycles.
/// @throws std::runtime_error If an include cannot be read or parsed.
void expand_installation_xincludes_recursive(pugi::xml_node parent,
                                             const std::filesystem::path &source_path,
                                             const EntityResolver &entities,
                                             std::set<std::filesystem::path> &active_includes)
{
    for (pugi::xml_node child = parent.first_child(); child;)
    {
        const pugi::xml_node next = child.next_sibling();
        if (is_include_element(child))
        {
            expand_include_node(parent, child, source_path, entities, active_includes);
        }
        else
        {
            expand_installation_xincludes_recursive(child, source_path, entities, active_includes);
        }
        child = next;
    }
}

/// @brief Expands the generated kernel configuration screens (`*-kernel.xml`) of a page.
///
/// @details Only these includes are expanded, wherever they are, so the
/// rest of the page (and the commands read from it) stays as it was.
///
/// @param doc Parsed page.
/// @param source_path Path of the page.
/// @param entities Entity resolver for included files.
/// @param active_includes Include stack used to detect cycles.
/// @throws std::runtime_error If an include cannot be read or parsed.
void expand_kernel_xincludes(pugi::xml_document &doc, const std::filesystem::path &source_path,
                             const EntityResolver &entities,
                             std::set<std::filesystem::path> &active_includes)
{
    constexpr std::string_view kKernelSuffix = "-kernel.xml";
    // Collect first: expanding changes the tree the query walked.
    std::vector<pugi::xml_node> includes;
    for (const pugi::xpath_node &found : doc.select_nodes("//*[@href]"))
    {
        const pugi::xml_node node = found.node();
        if (is_include_element(node) &&
            std::string_view(node.attribute("href").as_string()).ends_with(kKernelSuffix))
        {
            includes.push_back(node);
        }
    }
    for (const pugi::xml_node &include : includes)
    {
        expand_include_node(include.parent(), include, source_path, entities, active_includes);
    }
}
} // namespace

std::string expand_installation_xincludes(const std::string &xml,
                                          const std::filesystem::path &source_path,
                                          const EntityResolver &entities)
{
    pugi::xml_document doc;
    // Keep processing instructions such as <?dbhtml filename="x7lib.html"?>;
    // the loader uses them to map rendered page names to section ids.
    if (!doc.load_string(xml.c_str(), pugi::parse_default | pugi::parse_pi))
        return xml;
    std::set<std::filesystem::path> active_includes{std::filesystem::weakly_canonical(source_path)};
    expand_kernel_xincludes(doc, source_path, entities, active_includes);
    for (const pugi::xpath_node installation : doc.select_nodes("//*[@role='installation']"))
    {
        expand_installation_xincludes_recursive(installation.node(), source_path, entities,
                                                active_includes);
    }
    std::ostringstream expanded_xml;
    doc.save(expanded_xml, "", pugi::format_raw);
    return expanded_xml.str();
}

} // namespace alfs::parser::docbook_xml
