#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include <pugixml.hpp>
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

        void expand_installation_xincludes(
            pugi::xml_node parent,
            const std::filesystem::path &source_path,
            const EntityResolver &entities,
            std::set<std::filesystem::path> &active_includes)
        {
            for (pugi::xml_node child = parent.first_child(); child;)
            {
                const pugi::xml_node next = child.next_sibling();
                const std::string_view name = child.name();
                if (child.type() == pugi::node_element &&
                    (name == "xi:include" || name == "include"))
                {
                    const std::string href = child.attribute("href").as_string();
                    if (href.empty() || child.attribute("xpointer") ||
                        child.attribute("parse").as_string() == std::string_view("text") ||
                        href.find("://") != std::string::npos)
                    {
                        child = next;
                        continue;
                    }

                    const auto included_path =
                        std::filesystem::weakly_canonical(source_path.parent_path() / href);
                    if (!std::filesystem::exists(included_path))
                        throw std::runtime_error(
                            "Missing XInclude file '" + included_path.string() +
                            "' referenced from '" + source_path.string() + "'.");
                    if (!active_includes.insert(included_path).second)
                        throw std::runtime_error(
                            "Cyclic XInclude detected for '" + included_path.string() + "'.");

                    std::ifstream included_file(included_path);
                    if (!included_file)
                        throw std::runtime_error(
                            "Failed to read XInclude file '" + included_path.string() + "'.");
                    std::stringstream included_content;
                    included_content << included_file.rdbuf();
                    if (included_file.bad())
                        throw std::runtime_error(
                            "Failed to read XInclude file '" + included_path.string() + "'.");

                    EntityResolver included_entities = entities;
                    const std::string raw_included_content = included_content.str();
                    included_entities.load_inline_doctype(
                        raw_included_content, included_path.parent_path());
                    pugi::xml_document included_doc;
                    const std::string expanded_content =
                        included_entities.expand(raw_included_content);
                    const pugi::xml_parse_result result =
                        included_doc.load_string(expanded_content.c_str());
                    if (!result)
                        throw std::runtime_error(
                            "Failed to parse XInclude file '" + included_path.string() +
                            "': " + result.description());

                    expand_installation_xincludes(
                        included_doc.document_element(),
                        included_path,
                        included_entities,
                        active_includes);
                    parent.insert_copy_before(included_doc.document_element(), child);
                    parent.remove_child(child);
                    active_includes.erase(included_path);
                }
                else
                {
                    expand_installation_xincludes(
                        child, source_path, entities, active_includes);
                }
                child = next;
            }
        }

        std::string expand_installation_xincludes(
            const std::string &xml,
            const std::filesystem::path &source_path,
            const EntityResolver &entities)
        {
            pugi::xml_document doc;
            if (!doc.load_string(xml.c_str()))
                return xml;

            std::set<std::filesystem::path> active_includes{
                std::filesystem::weakly_canonical(source_path)};
            for (pugi::xpath_node installation : doc.select_nodes("//*[@role='installation']"))
            {
                expand_installation_xincludes(
                    installation.node(), source_path, entities, active_includes);
            }

            std::ostringstream expanded_xml;
            doc.save(expanded_xml, "", pugi::format_raw);
            return expanded_xml.str();
        }

        bool is_explanatory_dependency_xref(const pugi::xml_node &node)
        {
            const pugi::xml_node previous = node.previous_sibling();
            if (previous.type() != pugi::node_pcdata && previous.type() != pugi::node_cdata)
                return false;

            std::string preceding_text = previous.value();
            std::transform(preceding_text.begin(), preceding_text.end(), preceding_text.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (const auto last = preceding_text.find_last_not_of(" \t\r\n");
                last != std::string::npos)
                preceding_text.resize(last + 1);
            return preceding_text.ends_with("required for");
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
                if (is_explanatory_dependency_xref(node))
                    continue;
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
                    if (!matches_revision(sibling, init_system))
                        continue;

                    for (pugi::xpath_node xnode : sibling.select_nodes(".//xref"))
                    {
                        const std::string linkend = xnode.node().attribute("linkend").as_string();
                        if (!linkend.empty())
                            dependencies.push_back(linkend);
                    }
                }
            }
            return dependencies;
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
                if (art.url.empty() || art.url.ends_with('/'))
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

        std::vector<std::string> extract_package_filenames(
            const pugi::xml_node &download_sect,
            std::string_view init_system)
        {
            std::vector<std::string> filenames;
            std::unordered_set<std::string> seen;
            for (pugi::xpath_node literal_node : download_sect.select_nodes(".//literal"))
            {
                std::string contents;
                collect_text_recursive(literal_node.node(), init_system, contents);
                std::istringstream lines(contents);
                std::string line;
                while (std::getline(lines, line))
                {
                    const auto first = line.find_first_not_of(" \t\r\n");
                    if (first == std::string::npos)
                        continue;
                    const auto last = line.find_last_not_of(" \t\r\n");
                    line = line.substr(first, last - first + 1);
                    if (line.starts_with('#'))
                        continue;

                    const bool archive =
                        line.ends_with(".tar.xz") || line.ends_with(".tar.gz") ||
                        line.ends_with(".tar.bz2") || line.ends_with(".tar.zst") ||
                        line.ends_with(".tgz") || line.ends_with(".zip");
                    if (archive && seen.insert(line).second)
                        filenames.push_back(std::move(line));
                }
            }
            return filenames;
        }

        struct OrderedBookFile
        {
            std::filesystem::path path;
            std::vector<std::string> menu_path;
        };

        std::vector<OrderedBookFile> ordered_book_files(
            const std::filesystem::path &book_root,
            const EntityResolver &book_entities,
            std::string_view init_system)
        {
            namespace fs = std::filesystem;
            const fs::path canonical_root =
                fs::weakly_canonical(book_root);
            std::vector<OrderedBookFile> files;
            std::set<fs::path> visited;

            std::function<void(const fs::path &, std::vector<std::string>)> visit =
                [&](const fs::path &path, std::vector<std::string> menu_path)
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
                files.push_back({canonical, menu_path});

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
            }
            return files;
        }
    } // namespace

    BookLoader::BookLoader(std::string init_system)
        : book_source_(BookSource::BLFS), init_system_(std::move(init_system)) {}

    void BookLoader::set_book_source(BookSource source) { book_source_ = source; }
    BookSource BookLoader::book_source() const { return book_source_; }
    const std::string &BookLoader::init_system() const { return init_system_; }

    ExecContext BookLoader::default_context(const std::filesystem::path &) const
    {
        return ExecContext::ChrootRoot;
    }

    bool BookLoader::is_buildable(const std::filesystem::path &) const
    {
        return true;
    }

    std::string BookLoader::node_prefix() const { return "blfs:"; }

    bool BookLoader::include_external_dependency_links(bool) const
    {
        return false;
    }

    LfsFamilyBookLoader::LfsFamilyBookLoader(std::string init_system)
        : BookLoader(std::move(init_system)) {}

    ExecContext LfsFamilyBookLoader::default_context(
        const std::filesystem::path &relative) const
    {
        const std::string path = relative.generic_string();
        if (path.starts_with("chapter05/") || path.starts_with("chapter06/"))
            return ExecContext::HostCrossUser;
        return ExecContext::ChrootRoot;
    }

    bool LfsFamilyBookLoader::is_buildable(const std::filesystem::path &relative) const
    {
        return is_lfs_build_chapter(relative.generic_string());
    }

    LfsBookLoader::LfsBookLoader(std::string init_system)
        : LfsFamilyBookLoader(std::move(init_system))
    {
        set_book_source(BookSource::LFS);
    }

    std::string LfsBookLoader::node_prefix() const { return "lfs:"; }

    MlfsBookLoader::MlfsBookLoader(std::string init_system)
        : LfsFamilyBookLoader(std::move(init_system))
    {
        set_book_source(BookSource::MLFS);
    }

    std::string MlfsBookLoader::node_prefix() const { return "mlfs:"; }

    BlfsBookLoader::BlfsBookLoader(std::string init_system)
        : BookLoader(std::move(init_system))
    {
        set_book_source(BookSource::BLFS);
    }

    std::string BlfsBookLoader::node_prefix() const { return "blfs:"; }

    GlfsBookLoader::GlfsBookLoader(std::string init_system)
        : BookLoader(std::move(init_system))
    {
        set_book_source(BookSource::GLFS);
    }

    std::string GlfsBookLoader::node_prefix() const { return "glfs:"; }

    bool GlfsBookLoader::include_external_dependency_links(bool has_package_section) const
    {
        return !has_package_section;
    }

    SlfsBookLoader::SlfsBookLoader(std::string init_system)
        : BookLoader(std::move(init_system))
    {
        set_book_source(BookSource::SLFS);
    }

    std::string SlfsBookLoader::node_prefix() const { return "slfs:"; }

    bool SlfsBookLoader::include_external_dependency_links(bool) const
    {
        return true;
    }

    std::optional<PackageNode> BookLoader::parse_package_xml(
        const std::string &resolved_xml_content,
        ExecContext context) const
    {
        return parse_package_xml_impl(resolved_xml_content, context);
    }

    std::optional<PackageNode> BookLoader::parse_package_xml(
        const std::string &resolved_xml_content,
        BookSource book,
        ExecContext context) const
    {
        auto loader = make_book_loader(book, init_system_);
        return loader->parse_package_xml(resolved_xml_content, context);
    }

    std::optional<PackageNode> BookLoader::parse_package_xml_impl(
        const std::string &resolved_xml_content,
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
        node.book = book_source_;
        node.context = default_context;
        node.xml_id = section.attribute("id").as_string();
        if (node.xml_id.empty())
            return std::nullopt;

        node.node_id = node_prefix() + node.xml_id;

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
        const bool include_external_links =
            include_external_dependency_links(static_cast<bool>(pkg_sect));
        node.dependencies.required = extract_dep_links(
            dependency_sect, "required", init_system_, include_external_links);
        node.dependencies.recommended = extract_dep_links(
            dependency_sect, "recommended", init_system_, include_external_links);
        node.dependencies.optional = extract_dep_links(
            dependency_sect, "optional", init_system_, include_external_links);
        if (pkg_sect)
        {
            node.artifacts = extract_artifacts(pkg_sect, init_system_);
            node.dependency_sections =
                extract_dependency_section_links(pkg_sect, init_system_);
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

        pugi::xml_node installation_sect;
        if (section.attribute("role").as_string() == std::string_view("installation"))
        {
            installation_sect = section;
        }
        else
        {
            installation_sect = section.select_node(".//*[@role='installation']").node();
        }
        if (!installation_sect)
        {
            for (pugi::xml_node candidate : section.children())
            {
                if (!is_section_element(candidate.name()) || candidate.attribute("role"))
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

                std::string cmd_block;
                collect_text_recursive(ui_node, init_system_, cmd_block);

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
        }

        const pugi::xml_node step_scope = installation_sect ? installation_sect : section;
        std::vector<BuildStep> installation_steps;
        if (installation_sect || !pkg_sect)
        {
            const std::string command_prefix =
                download_directory.empty() ? "" : "cd /sources/" + download_directory + " &&\n";
            installation_steps = collect_steps(step_scope, command_prefix);
        }

        std::vector<std::string> package_filenames =
            extract_package_filenames(download_sect, init_system_);
        std::string package_list_filename;
        static const std::regex package_list_filename_pattern(R"(cat\s*>\s*([^\s]+)\s*<<)");
        for (const auto &step : download_steps)
        {
            for (const auto &command : step.commands)
            {
                std::smatch match;
                if (std::regex_search(command, match, package_list_filename_pattern))
                {
                    package_list_filename = match[1].str();
                    break;
                }
            }
            if (!package_list_filename.empty())
                break;
        }

        static const std::regex package_loop_pattern(
            R"(for\s+package\s+in\s+\$\(([^)]*)\))");
        static const std::regex package_loop_header_pattern(
            R"(for\s+package\s+in\s+\$\([^)]*\))");
        std::vector<size_t> package_loop_steps;
        for (size_t i = 0; i < installation_steps.size(); ++i)
        {
            if (installation_steps[i].commands.size() != 1)
                continue;
            std::smatch match;
            if (std::regex_search(installation_steps[i].commands.front(), match, package_loop_pattern) &&
                !package_list_filename.empty() &&
                match[1].str().find(package_list_filename) != std::string::npos &&
                match[1].str().find("grep") != std::string::npos)
            {
                package_loop_steps.push_back(i);
            }
        }

        bool split_package_group = !package_filenames.empty() && !package_loop_steps.empty();
        if (split_package_group)
        {
            const size_t first_loop = package_loop_steps.front();
            const size_t last_loop = package_loop_steps.back();
            for (size_t i = first_loop; i <= last_loop; ++i)
            {
                if (std::find(package_loop_steps.begin(), package_loop_steps.end(), i) ==
                    package_loop_steps.end())
                {
                    split_package_group = false;
                    break;
                }
            }
        }

        if (split_package_group)
        {
            for (size_t i = 0; i < download_steps.size(); ++i)
            {
                download_steps[i].resume_unit = "download:" + std::to_string(i);
                node.steps.push_back(std::move(download_steps[i]));
            }

            for (size_t i = 0; i < package_loop_steps.front(); ++i)
            {
                installation_steps[i].resume_unit = "setup:" + std::to_string(i);
                node.steps.push_back(std::move(installation_steps[i]));
            }

            std::string download_base_url;
            for (pugi::xpath_node link : pkg_sect.select_nodes(".//itemizedlist/listitem/para/ulink"))
            {
                pugi::xml_node ulink = link.node();
                if (!matches_revision(ulink, init_system_))
                    continue;
                const std::string url = ulink.attribute("url").as_string();
                if (url.ends_with('/'))
                {
                    download_base_url = url;
                    break;
                }
            }

            for (size_t phase = 0; phase < package_loop_steps.size(); ++phase)
            {
                const size_t loop_index = package_loop_steps[phase];
                for (const auto &filename : package_filenames)
                {
                    BuildStep package_step;
                    package_step.role = installation_steps[loop_index].role;
                    package_step.resume_unit =
                        "package:" + filename +
                        (phase == 0 ? "" : ":phase-" + std::to_string(phase + 1));
                    package_step.allow_failure = installation_steps[loop_index].allow_failure;

                    std::string command = installation_steps[loop_index].commands.front();
                    command = std::regex_replace(
                        command, package_loop_header_pattern,
                        "for package in '" + filename + "'",
                        std::regex_constants::format_first_only);
                    package_step.commands.push_back(std::move(command));
                    node.steps.push_back(std::move(package_step));
                }
            }

            for (const auto &filename : package_filenames)
            {
                if (!download_base_url.empty())
                {
                    SourceArtifact artifact;
                    artifact.url = download_base_url + filename;
                    artifact.filename = filename;
                    node.artifacts.push_back(std::move(artifact));
                }
            }

            for (size_t i = package_loop_steps.back() + 1; i < installation_steps.size(); ++i)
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

        node.buildable = !node.steps.empty();
        return node;
    }

    std::vector<PackageNode> BookLoader::load_book_directory(
        const std::filesystem::path &book_root,
        BookSource book) const
    {
        auto loader = make_book_loader(book, init_system_);
        return loader->load_book_directory(book_root);
    }

    std::vector<PackageNode> BookLoader::load_book_directory(
        const std::filesystem::path &book_root) const
    {
        std::vector<PackageNode> results;
        if (!std::filesystem::exists(book_root))
            return results;

        EntityResolver entities;
        entities.load_book_entities(book_root);
        std::unordered_set<std::string> known_node_ids;

        for (const auto &[path, menu_path] : ordered_book_files(book_root, entities, init_system_))
        {
            std::ifstream in(path);
            std::stringstream buf;
            buf << in.rdbuf();
            std::string raw_xml = buf.str();

            EntityResolver file_entities = entities;
            file_entities.load_inline_doctype(raw_xml, path.parent_path());
            std::string expanded = file_entities.expand(raw_xml);
            expanded = expand_installation_xincludes(expanded, path, file_entities);

            const std::filesystem::path canonical_root =
                std::filesystem::weakly_canonical(book_root);
            const std::filesystem::path canonical_path =
                std::filesystem::weakly_canonical(path);
            const std::string relative = canonical_path.lexically_relative(canonical_root).generic_string();
            const std::filesystem::path relative_path(relative);
            ExecContext ctx = default_context(relative_path);

            if (auto pkg = parse_package_xml(expanded, ctx))
            {
                if (!menu_path.empty())
                    pkg->menu_path = menu_path;
                if (!is_buildable(relative_path))
                {
                    pkg->steps.clear();
                    pkg->buildable = false;
                }
                known_node_ids.insert(pkg->node_id);
                results.push_back(std::move(*pkg));
            }

            pugi::xml_document catalog_doc;
            if (catalog_doc.load_string(expanded.c_str()))
            {
                const std::string prefix = node_prefix();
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

                    if (section)
                    {
                        if (!is_buildable(relative_path))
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
                    reference.book = book_source();
                    reference.buildable = false;
                    reference.auto_schedule = false;
                    results.push_back(std::move(reference));
                }
            }
        }

        std::unordered_map<std::string, const PackageNode *> nodes_by_id;
        for (const auto &node : results)
            nodes_by_id.emplace(node.node_id, &node);

        const std::string book_prefix = node_prefix();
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
                    section_dependencies.optional.empty())
                    continue;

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

    std::unique_ptr<BookLoader> make_book_loader(BookSource book, std::string init_system)
    {
        switch (book)
        {
        case BookSource::LFS:
            return std::make_unique<LfsBookLoader>(std::move(init_system));
        case BookSource::MLFS:
            return std::make_unique<MlfsBookLoader>(std::move(init_system));
        case BookSource::BLFS:
            return std::make_unique<BlfsBookLoader>(std::move(init_system));
        case BookSource::GLFS:
            return std::make_unique<GlfsBookLoader>(std::move(init_system));
        case BookSource::SLFS:
            return std::make_unique<SlfsBookLoader>(std::move(init_system));
        case BookSource::Custom:
            return std::make_unique<BlfsBookLoader>(std::move(init_system));
        }
        return std::make_unique<BlfsBookLoader>(std::move(init_system));
    }
} // namespace alfs::parser
