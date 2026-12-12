#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>

namespace alfs::parser::DocBookXml
{
bool matches_revision(
    const pugi::xml_node &node,
    std::string_view init_system)
{
    for (pugi::xml_node current = node;
         current;
         current = current.parent())
    {
        std::string_view revision =
            current.attribute("revision").as_string();
        if (!revision.empty() && revision != init_system)
            return false;
    }
    return true;
}

bool is_admonition_element(std::string_view name)
{
    return name == "note" || name == "important" ||
           name == "warning" || name == "caution" || name == "tip";
}

bool is_in_admonition(
    const pugi::xml_node &node,
    const pugi::xml_node &stop_at)
{
    for (pugi::xml_node current = node;
         current && current != stop_at;
         current = current.parent())
    {
        if (is_admonition_element(current.name()))
            return true;
    }
    return false;
}

void collect_text_recursive(
    const pugi::xml_node &node,
    std::string_view init_system,
    std::string &out,
    bool skip_admonitions)
{
    for (pugi::xml_node child : node.children())
    {
        if (child.type() == pugi::node_pcdata ||
            child.type() == pugi::node_cdata)
        {
            out += child.value();
        }
        else if (child.type() == pugi::node_element)
        {
            if (!matches_revision(child, init_system))
                continue;
            if (skip_admonitions &&
                is_admonition_element(child.name()))
                continue;
            collect_text_recursive(
                child, init_system, out, skip_admonitions);
        }
    }
}

namespace
{
    /// @brief Expands nested installation xi:include nodes in one XML tree.
    /// @param parent Parent node receiving included content.
    /// @param source_path Path of the XML file containing the include.
    /// @param entities Entity resolver for included files.
    /// @param active_includes Include stack used to detect cycles.
    /// @throws std::runtime_error If an include cannot be read or parsed.
    void expand_installation_xincludes_recursive(
        pugi::xml_node parent,
        const std::filesystem::path &source_path,
        const EntityResolver &entities,
        std::set<std::filesystem::path> &active_includes)
    {
        for (pugi::xml_node child = parent.first_child(); child;)
        {
            pugi::xml_node next = child.next_sibling();
            std::string_view name = child.name();
            if (child.type() == pugi::node_element &&
                (name == "xi:include" || name == "include"))
            {
                const std::string href =
                    child.attribute("href").as_string();
                if (href.empty() || child.attribute("xpointer") ||
                    child.attribute("parse").as_string() ==
                        std::string_view("text") ||
                    href.find("://") != std::string::npos)
                {
                    child = next;
                    continue;
                }
                const std::filesystem::path included_path =
                    std::filesystem::weakly_canonical(
                        source_path.parent_path() / href);
                if (!std::filesystem::exists(included_path))
                    throw std::runtime_error(
                        "Missing XInclude file '" +
                        included_path.string() + "' referenced from '" +
                        source_path.string() + "'.");
                if (!active_includes.insert(included_path).second)
                    throw std::runtime_error(
                        "Cyclic XInclude detected for '" +
                        included_path.string() + "'.");
                std::ifstream included_file(included_path);
                if (!included_file)
                    throw std::runtime_error(
                        "Failed to read XInclude file '" +
                        included_path.string() + "'.");
                std::stringstream included_content;
                included_content << included_file.rdbuf();
                if (included_file.bad())
                    throw std::runtime_error(
                        "Failed to read XInclude file '" +
                        included_path.string() + "'.");
                EntityResolver included_entities = entities;
                const std::string raw =
                    included_content.str();
                included_entities.load_inline_doctype(
                    raw, included_path.parent_path());
                pugi::xml_document included_doc;
                pugi::xml_parse_result result =
                    included_doc.load_string(
                        included_entities.expand(raw).c_str());
                if (!result)
                    throw std::runtime_error(
                        "Failed to parse XInclude file '" +
                        included_path.string() + "': " +
                        result.description());
                expand_installation_xincludes_recursive(
                    included_doc.document_element(),
                    included_path,
                    included_entities,
                    active_includes);
                parent.insert_copy_before(
                    included_doc.document_element(), child);
                parent.remove_child(child);
                active_includes.erase(included_path);
            }
            else
            {
                expand_installation_xincludes_recursive(
                    child, source_path, entities, active_includes);
            }
            child = next;
        }
    }
}

std::string expand_installation_xincludes(
    const std::string &xml,
    const std::filesystem::path &source_path,
    const EntityResolver &entities)
{
    pugi::xml_document doc;
    // Keep processing instructions such as <?dbhtml filename="x7lib.html"?>;
    // the loader uses them to map rendered page names to section ids.
    if (!doc.load_string(xml.c_str(), pugi::parse_default | pugi::parse_pi))
        return xml;
    std::set<std::filesystem::path> active_includes{
        std::filesystem::weakly_canonical(source_path)};
    for (pugi::xpath_node installation :
         doc.select_nodes("//*[@role='installation']"))
    {
        expand_installation_xincludes_recursive(
            installation.node(),
            source_path,
            entities,
            active_includes);
    }
    std::ostringstream expanded_xml;
    doc.save(expanded_xml, "", pugi::format_raw);
    return expanded_xml.str();
}

} // namespace alfs::parser::DocBookXml
