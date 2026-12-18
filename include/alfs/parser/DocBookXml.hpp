#pragma once

#include <pugixml.hpp>

#include <filesystem>
#include <set>
#include <string>
#include <string_view>

namespace alfs::parser
{
class EntityResolver;
}

namespace alfs::parser::docbook_xml
{
/// @brief Checks whether an XML node is active for the configured init system.
/// @param node XML node to inspect.
/// @param init_system Active init-system identifier.
/// @return True when all revision ancestors permit the node.
[[nodiscard]] bool matches_revision(const pugi::xml_node &node, std::string_view init_system);

/// @brief Checks whether an XML node belongs to an admonition element.
/// @param node XML node to inspect.
/// @return True for note, important, warning, caution, or tip elements.
[[nodiscard]] bool is_admonition_element(std::string_view name);

/// @brief Checks whether a node is contained in an admonition before a stop node.
/// @param node XML node to inspect.
/// @param stop_at Ancestor at which traversal stops.
/// @return True when an admonition ancestor exists.
[[nodiscard]] bool is_in_admonition(const pugi::xml_node &node, const pugi::xml_node &stop_at);

/// @brief Collects text recursively with revision and optional admonition filtering.
/// @param node XML node whose descendants are collected.
/// @param init_system Active init-system identifier.
/// @param out Destination receiving collected text.
/// @param skip_admonitions Whether admonition elements should be excluded.
/// @throws None.
void collect_text_recursive(const pugi::xml_node &node, std::string_view init_system,
                            std::string &out, bool skip_admonitions = false);

/// @brief Expands installation-role xi:include nodes and the generated kernel
///        configuration screens (`*-kernel.xml`, wherever they are).
/// @param xml XML document text to expand.
/// @param source_path Path of the source XML document.
/// @param entities Entity resolver used for included XML.
/// @return XML text with installation includes expanded.
/// @throws std::runtime_error If an include is missing, cyclic, unreadable, or invalid.
std::string expand_installation_xincludes(const std::string &xml,
                                          const std::filesystem::path &source_path,
                                          const EntityResolver &entities);

} // namespace alfs::parser::docbook_xml
