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
#include <set>
#include <unordered_set>

namespace alfs::parser
{
    using namespace alfs::core;

    namespace
    {
        bool is_section_element(std::string_view name)
        {
            return name.size() == 5 && name.starts_with("sect") &&
                   name[4] >= '1' && name[4] <= '9';
        }

        bool is_lfs_build_chapter(std::string_view relative)
        {
            return relative.starts_with("chapter05/") ||
                   relative.starts_with("chapter06/") ||
                   relative.starts_with("chapter07/") ||
                   relative.starts_with("chapter08/") ||
                   relative.starts_with("chapter09/") ||
                   relative.starts_with("chapter10/") ||
                   relative.starts_with("chapter11/");
        }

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

        std::vector<std::filesystem::path> ordered_book_files(
            const std::filesystem::path &book_root,
            const EntityResolver &book_entities)
        {
            namespace fs = std::filesystem;
            const fs::path canonical_root =
                fs::weakly_canonical(book_root);
            std::vector<fs::path> files;
            std::set<fs::path> visited;

            std::function<void(const fs::path &)> visit = [&](const fs::path &path)
            {
                std::error_code ec;
                const fs::path canonical = fs::weakly_canonical(path, ec);
                if (ec || !fs::is_regular_file(canonical) ||
                    canonical.extension() != ".xml" ||
                    !visited.insert(canonical).second)
                {
                    return;
                }

                const fs::path relative = canonical.lexically_relative(canonical_root);
                if (relative.empty() || *relative.begin() == "..")
                {
                    return;
                }
                files.push_back(canonical);

                std::ifstream input(canonical);
                std::stringstream source;
                source << input.rdbuf();
                const std::string raw_xml = source.str();
                EntityResolver file_entities = book_entities;
                file_entities.load_inline_doctype(raw_xml, canonical.parent_path());
                const std::string expanded_xml = file_entities.expand(raw_xml);

                pugi::xml_document doc;
                if (!doc.load_string(expanded_xml.c_str()))
                {
                    return;
                }
                if (std::string_view(doc.document_element().name()) == "sect1")
                    return;
                std::function<void(const pugi::xml_node &)> visit_includes =
                    [&](const pugi::xml_node &node)
                {
                    for (const pugi::xml_node child : node.children())
                    {
                        if (std::string_view(child.name()) == "xi:include")
                        {
                            const std::string href = child.attribute("href").as_string();
                            if (!href.empty() && href.find("://") == std::string::npos)
                            {
                                visit(canonical.parent_path() / href);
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
                visit(book_root / "index.xml");
            }
            else
            {
                for (const auto &entry : fs::recursive_directory_iterator(book_root))
                {
                    if (entry.is_regular_file() && entry.path().extension() == ".xml")
                    {
                        files.push_back(fs::weakly_canonical(entry.path()));
                    }
                }
                std::sort(files.begin(), files.end());
            }
            return files;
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

        pugi::xml_node section = doc.document_element();
        const std::string_view section_name = section.name();
        if (!is_section_element(section_name) || !matches_revision(section, init_system_))
            return std::nullopt;

        PackageNode node;
        node.book = book;
        node.context = default_context;
        node.xml_id = section.attribute("id").as_string();
        if (node.xml_id.empty())
            return std::nullopt;

        std::string book_prefix =
            (book == BookSource::LFS) ? "lfs:" :
            (book == BookSource::MLFS) ? "mlfs:" :
            (book == BookSource::BLFS) ? "blfs:" :
            (book == BookSource::SLFS) ? "slfs:" :
                                         "glfs:";
        node.node_id = book_prefix + node.xml_id;

        std::string title_text;
        if (pugi::xml_node title_node = section.child("title"))
        {
            collect_text_recursive(title_node, init_system_, title_text);
        }
        node.name = std::move(title_text);

        pugi::xml_node pkg_sect;
        if (section_name == "sect1")
            pkg_sect = section.select_node("sect2[@role='package']").node();
        node.auto_schedule = static_cast<bool>(pkg_sect);
        if (pkg_sect)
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

        pugi::xml_node installation_sect = section.select_node(".//sect2[@role='installation']").node();
        if (!installation_sect)
        {
            for (pugi::xml_node candidate : section.children("sect2"))
            {
                if (candidate.attribute("role"))
                    continue;
                std::string title;
                collect_text_recursive(candidate.child("title"), init_system_, title);
                if (title.starts_with("Installation") || title.starts_with("Installing"))
                {
                    installation_sect = candidate;
                    break;
                }
            }
        }

        const pugi::xml_node step_scope = installation_sect ? installation_sect : section;
        if (installation_sect || !pkg_sect)
        {
            for (pugi::xpath_node uinput : step_scope.select_nodes(".//screen/userinput"))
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

        node.buildable = !node.steps.empty();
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
        std::unordered_set<std::string> known_node_ids;

        for (const auto &path : ordered_book_files(book_root, entities))
        {
            std::ifstream in(path);
            std::stringstream buf;
            buf << in.rdbuf();
            std::string raw_xml = buf.str();

            EntityResolver file_entities = entities;
            file_entities.load_inline_doctype(raw_xml, path.parent_path());
            std::string expanded = file_entities.expand(raw_xml);

            const std::filesystem::path canonical_root =
                std::filesystem::weakly_canonical(book_root);
            const std::filesystem::path canonical_path =
                std::filesystem::weakly_canonical(path);
            const std::string relative = canonical_path.lexically_relative(canonical_root).generic_string();
            ExecContext ctx = ExecContext::ChrootRoot;
            const bool is_lfs_family = book == BookSource::LFS || book == BookSource::MLFS;
            if (is_lfs_family &&
                (relative.starts_with("chapter05/") || relative.starts_with("chapter06/")))
                ctx = ExecContext::HostCrossUser;

            if (auto pkg = parse_package_xml(expanded, book, ctx))
            {
                if (is_lfs_family)
                {
                    if (!is_lfs_build_chapter(relative))
                    {
                        pkg->steps.clear();
                        pkg->buildable = false;
                    }
                }
                known_node_ids.insert(pkg->node_id);
                results.push_back(std::move(*pkg));
            }

            pugi::xml_document catalog_doc;
            if (catalog_doc.load_string(expanded.c_str()))
            {
                const std::string prefix =
                    (book == BookSource::LFS) ? "lfs:" :
                    (book == BookSource::MLFS) ? "mlfs:" :
                    (book == BookSource::BLFS) ? "blfs:" :
                    (book == BookSource::SLFS) ? "slfs:" :
                                                 "glfs:";
                for (pugi::xpath_node id_node : catalog_doc.select_nodes("//*[@id]"))
                {
                    const pugi::xml_node node = id_node.node();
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
                        node.print(serialized, "", pugi::format_raw);
                        section = parse_package_xml(serialized.str(), book, ctx);
                    }

                    if (section)
                    {
                        if (is_lfs_family)
                        {
                            if (!is_lfs_build_chapter(relative))
                            {
                                section->steps.clear();
                                section->buildable = false;
                            }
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
                    reference.book = book;
                    reference.buildable = false;
                    reference.auto_schedule = false;
                    results.push_back(std::move(reference));
                }
            }
        }
        return results;
    }
} // namespace alfs::parser
