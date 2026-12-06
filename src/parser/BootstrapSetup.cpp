#include "alfs/parser/BootstrapSetup.hpp"

#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>

#include <fstream>
#include <sstream>
#include <stdexcept>

namespace alfs::parser::BootstrapSetup
{
void extract_bootstrap_setup(
    const std::filesystem::path &book_root,
    std::string_view init_system,
    core::BuildPlan &plan)
{
    EntityResolver entities;
    entities.load_book_entities(book_root);
    const std::filesystem::path environment_path =
        book_root / "chapter04" / "settingenviron.xml";
    std::ifstream input(environment_path);
    if (!input)
        return;
    std::stringstream buffer;
    buffer << input.rdbuf();
    std::string raw = buffer.str();
    EntityResolver file_entities = entities;
    file_entities.load_inline_doctype(raw, environment_path.parent_path());
    pugi::xml_document document;
    pugi::xml_parse_result result =
        document.load_string(file_entities.expand(raw).c_str());
    if (!result)
        throw std::runtime_error(
            "Unable to parse bootstrap XML " +
            environment_path.string() + ": " +
            result.description());

    for (pugi::xpath_node input_node :
         document.select_nodes(".//screen//userinput"))
    {
        pugi::xml_node userinput = input_node.node();
        if (!DocBookXml::matches_revision(userinput, init_system))
            continue;
        std::string command;
        DocBookXml::collect_text_recursive(
            userinput, init_system, command);
        const std::size_t bashrc = command.find("cat > ~/.bashrc");
        if (bashrc == std::string::npos)
            continue;
        const std::size_t heredoc =
            command.find("<< \"EOF\"", bashrc);
        if (heredoc == std::string::npos)
            continue;
        std::size_t body_start =
            heredoc + std::string_view("<< \"EOF\"").size();
        while (body_start < command.size() &&
               (command[body_start] == '\r' ||
                command[body_start] == '\n'))
            ++body_start;
        const std::size_t body_end =
            command.find("\nEOF", body_start);
        if (body_end != std::string::npos)
        {
            plan.host_cross_env_script =
                command.substr(body_start, body_end - body_start);
        }
        break;
    }
}

} // namespace alfs::parser::BootstrapSetup
