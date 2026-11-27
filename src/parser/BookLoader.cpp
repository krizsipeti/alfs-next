#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include <pugixml.hpp>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::parser
{
    using namespace alfs::core;

    namespace
    {
        bool matches_revision(const pugi::xml_node &node, std::string_view init_system)
        {
            for (pugi::xml_node curr = node; curr; curr = curr.parent())
            {
                std::string_view rev = curr.attribute("revision").as_string();
                if (!rev.empty() && rev != init_system)
                {
                    return false;
                }
            }
            return true;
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

        void collect_text_recursive(const pugi::xml_node &node, std::string_view init_system, std::string &out)
        {
            for (pugi::xml_node child : node.children())
            {
                if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
                {
                    out += child.value();
                }
                else if (child.type() == pugi::node_element)
                {
                    if (!matches_revision(child, init_system))
                    {
                        continue;
                    }
                    collect_text_recursive(child, init_system, out);
                }
            }
        }

        std::vector<std::string> extract_dep_links(
            const pugi::xml_node &pkg_sect,
            std::string_view role,
            std::string_view init_system,
            bool include_external_links)
        {
            std::vector<std::string> deps;
            std::string xpath = "para[@role='" + std::string(role) + "']//xref";
            for (pugi::xpath_node xnode : pkg_sect.select_nodes(xpath.c_str()))
            {
                pugi::xml_node node = xnode.node();
                if (!matches_revision(node, init_system))
                {
                    continue;
                }
                std::string linkend = node.attribute("linkend").as_string();
                if (!linkend.empty())
                {
                    deps.push_back(linkend);
                }
            }
            if (include_external_links)
            {
                xpath = "para[@role='" + std::string(role) + "']//ulink";
                for (pugi::xpath_node unode : pkg_sect.select_nodes(xpath.c_str()))
                {
                    pugi::xml_node node = unode.node();
                    if (!matches_revision(node, init_system))
                    {
                        continue;
                    }

                    std::string dependency = node.attribute("linkend").as_string();
                    if (dependency.empty())
                    {
                        std::string url = node.attribute("url").as_string();
                        if (auto end = url.find_first_of("?#"); end != std::string::npos)
                        {
                            url.resize(end);
                        }
                        auto last = url.find_last_not_of('/');
                        if (last != std::string::npos)
                        {
                            auto start = url.find_last_of('/', last);
                            dependency = url.substr(
                                start == std::string::npos ? 0 : start + 1,
                                last - (start == std::string::npos ? 0 : start + 1) + 1);
                            if (dependency.ends_with(".html"))
                            {
                                dependency.resize(dependency.size() - 5);
                            }
                        }
                    }
                    if (!dependency.empty())
                    {
                        deps.push_back(std::move(dependency));
                    }
                }
            }
            return deps;
        }

        std::vector<SourceArtifact> extract_artifacts(
            const pugi::xml_node &pkg_sect,
            std::string_view init_system)
        {
            std::vector<SourceArtifact> artifacts;
            for (pugi::xpath_node item : pkg_sect.select_nodes(".//listitem/para"))
            {
                pugi::xml_node para = item.node();
                if (!matches_revision(para, init_system))
                    continue;

                pugi::xml_node ulink = para.child("ulink");
                if (!ulink || !matches_revision(ulink, init_system))
                    continue;

                SourceArtifact art;
                art.url = ulink.attribute("url").as_string();
                // Trim whitespace around expanded URL
                if (auto first = art.url.find_first_not_of(" \t\r\n"); first != std::string::npos)
                {
                    auto last = art.url.find_last_not_of(" \t\r\n");
                    art.url = art.url.substr(first, last - first + 1);
                }
                if (art.url.empty())
                    continue;

                if (auto pos = art.url.find_last_of('/'); pos != std::string::npos)
                {
                    art.filename = art.url.substr(pos + 1);
                }
                art.is_patch = (art.filename.find(".patch") != std::string::npos);

                std::string full_para;
                collect_text_recursive(para, init_system, full_para);

                std::smatch match;
                if (std::regex_search(full_para, match, std::regex(R"(SHA256\s+sum:\s*([a-fA-F0-9]{64}))")))
                {
                    art.hash_algo = "sha256";
                    art.checksum = match[1].str();
                }
                else if (std::regex_search(full_para, match, std::regex(R"(MD5\s+sum:\s*([a-fA-F0-9]{32}))")))
                {
                    art.hash_algo = "md5";
                    art.checksum = match[1].str();
                }

                artifacts.push_back(std::move(art));
            }
            return artifacts;
        }
    } // namespace

    BookLoader::BookLoader(std::string init_system) : init_system_(std::move(init_system)) {}

    std::optional<PackageNode> BookLoader::parse_package_xml(
        const std::string &resolved_xml_content,
        BookSource book,
        ExecContext default_context) const
    {
        pugi::xml_document doc;
        pugi::xml_parse_result res = doc.load_string(resolved_xml_content.c_str());
        if (!res)
        {
            return std::nullopt;
        }

        pugi::xml_node sect1 = doc.child("sect1");
        if (!sect1 || !matches_revision(sect1, init_system_))
            return std::nullopt;

        PackageNode node;
        node.book = book;
        node.context = default_context;
        node.xml_id = sect1.attribute("id").as_string();
        if (node.xml_id.empty())
            return std::nullopt;

        std::string book_prefix =
            (book == BookSource::LFS) ? "lfs:" :
            (book == BookSource::BLFS) ? "blfs:" :
            (book == BookSource::SLFS) ? "slfs:" :
                                         "glfs:";
        node.node_id = book_prefix + node.xml_id;

        std::string title_text;
        if (pugi::xml_node title_node = sect1.child("title"))
        {
            collect_text_recursive(title_node, init_system_, title_text);
        }
        node.name = std::move(title_text);

        if (pugi::xml_node pkg_sect = sect1.select_node("sect2[@role='package']").node())
        {
            node.artifacts = extract_artifacts(pkg_sect, init_system_);
            const bool include_external_links = book == BookSource::SLFS;
            node.dependencies.required = extract_dep_links(
                pkg_sect, "required", init_system_, include_external_links);
            node.dependencies.recommended = extract_dep_links(
                pkg_sect, "recommended", init_system_, include_external_links);
            node.dependencies.optional = extract_dep_links(
                pkg_sect, "optional", init_system_, include_external_links);
        }

        if (pugi::xml_node inst_sect = sect1.select_node("sect2[@role='installation']").node())
        {
            for (pugi::xpath_node uinput : inst_sect.select_nodes(".//screen/userinput"))
            {
                pugi::xml_node ui_node = uinput.node();
                if (!matches_revision(ui_node, init_system_))
                {
                    continue;
                }

                std::string remap = ui_node.attribute("remap").as_string();
                BuildStep step;
                step.role = map_remap_to_role(remap);
                step.allow_failure = (step.role == CommandRole::Test);

                std::string cmd_block;
                collect_text_recursive(ui_node, init_system_, cmd_block);

                if (!cmd_block.empty())
                {
                    step.commands.push_back(std::move(cmd_block));
                    node.steps.push_back(std::move(step));
                }
            }
        }

        if (node.steps.empty())
        {
            return std::nullopt;
        }
        return node;
    }

    std::vector<PackageNode> BookLoader::load_book_directory(
        const std::filesystem::path &book_root,
        BookSource book) const
    {
        std::vector<PackageNode> results;
        if (!std::filesystem::exists(book_root))
            return results;

        EntityResolver entities;
        entities.load_book_entities(book_root);

        for (const auto &entry : std::filesystem::recursive_directory_iterator(book_root))
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".xml")
                continue;

            std::ifstream in(entry.path());
            std::stringstream buf;
            buf << in.rdbuf();
            std::string raw_xml = buf.str();

            EntityResolver file_entities = entities;
            file_entities.load_inline_doctype(raw_xml, entry.path().parent_path());
            std::string expanded = file_entities.expand(raw_xml);

            ExecContext ctx = ExecContext::ChrootRoot;
            if (book == BookSource::LFS && entry.path().string().find("chapter05") != std::string::npos)
            {
                ctx = ExecContext::HostCrossUser;
            }

            if (auto pkg = parse_package_xml(expanded, book, ctx))
            {
                results.push_back(std::move(*pkg));
            }
        }
        return results;
    }
} // namespace alfs::parser
