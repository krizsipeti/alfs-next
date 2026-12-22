#include "alfs/parser/BookLoader.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include "alfs/parser/KernelOptionScreen.hpp"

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
using book_artifact_helpers::trim_text;
using docbook_xml::collect_text_recursive;
using docbook_xml::expand_installation_xincludes;
using docbook_xml::is_in_admonition;
using docbook_xml::matches_revision;

/// @brief Lets the account removals of a page's steps run a second time.
///
/// @details Applies command_markup::guard_account_removal() to every command,
/// so `userdel -r tester` no longer fails once the account is gone.
///
/// @param steps Steps of a page the base system runs without a package section.
/// @throws None.
void guard_account_removals(std::vector<BuildStep> &steps)
{
    for (BuildStep &step : steps)
    {
        for (std::string &command : step.commands)
            command = command_markup::guard_account_removal(command);
    }
}

} // namespace

using namespace detail;

BookLoader::BookLoader(std::unique_ptr<const BookPolicy> policy, std::string init_system,
                       std::string paper_size, LocaleSelection locales,
                       std::map<std::string, std::string> replaceables)
    : policy_(std::move(policy))
    , init_system_(std::move(init_system))
    , paper_size_(std::move(paper_size))
    , locales_(std::move(locales))
    , replaceables_(std::move(replaceables))
{
    if (!policy_)
        throw std::invalid_argument("Book policy must not be null");
}

void BookLoader::set_overrides(core::BookOverrides overrides)
{
    overrides_ = std::move(overrides);
}

const std::vector<std::string> &BookLoader::warnings() const
{
    return warnings_;
}

const BookPolicy &BookLoader::policy() const
{
    return *policy_;
}

const std::string &BookLoader::init_system() const
{
    return init_system_;
}

std::optional<PackageNode> BookLoader::parse_package_xml(const std::string &resolved_xml_content,
                                                         ExecContext context) const
{
    return parse_package_xml_impl(resolved_xml_content, context);
}

void BookLoader::extract_bootstrap_setup(const std::filesystem::path &book_root,
                                         std::string_view init_system, BuildPlan &plan)
{
    bootstrap_setup::extract_bootstrap_setup(book_root, init_system, plan);
}

/// @brief Parses package information and installation commands from DocBook XML.
///
/// @param resolved_xml_content XML content with entities already expanded.
/// @param default_context Execution context assigned to parsed build steps.
/// @return Parsed package node, or no value for invalid or unsupported XML.
/// @throws None.
std::optional<PackageNode>
BookLoader::parse_package_xml_impl(const std::string &resolved_xml_content,
                                   ExecContext default_context) const
{
    pugi::xml_document doc;
    const pugi::xml_parse_result res =
        doc.load_string(resolved_xml_content.c_str(), pugi::parse_default | pugi::parse_pi);
    if (!res)
    {
        return std::nullopt;
    }

    const pugi::xml_node section = doc.document_element();
    const std::string_view section_name = section.name();
    if (!is_section_element(section_name) || !matches_revision(section, init_system_))
        return std::nullopt;

    PackageNode node;
    node.book = policy_->book_source();
    node.context = default_context;
    node.xml_id = section.attribute("id").as_string();
    if (node.xml_id.empty())
        return std::nullopt;

    node.node_id = policy_->node_prefix() + node.xml_id;
    for (const pugi::xml_node child : section.children())
    {
        if (child.type() != pugi::node_pi || std::string_view(child.name()) != "dbhtml")
            continue;
        static const std::regex filename_pattern(R"(filename\s*=\s*["']([^"'/]+)\.html?["'])");
        std::smatch match;
        const std::string value = child.value();
        if (std::regex_search(value, match, filename_pattern) && match[1].str() != node.xml_id)
            node.html_name = match[1].str();
        break;
    }

    std::string title_text;
    if (const pugi::xml_node title_node = section.child("title"))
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
        for (const pugi::xml_node child : section.children())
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
    node.auto_schedule = static_cast<bool>(pkg_sect) || policy_->auto_schedules_page(node.xml_id);
    // A page the base system runs without a package (BookPolicy::auto_schedules_page())
    // builds and installs nothing of its own, and it runs again on a finished system
    // whenever an earlier base package is rebuilt.
    const bool base_page_without_package = !pkg_sect && node.auto_schedule;
    const pugi::xml_node dependency_sect = pkg_sect ? pkg_sect : section;
    // Sizes in such a page's text describe the whole system (LFS 7.13: "about 3 GB").
    if (!base_page_without_package)
    {
        node.estimated_sbu = extract_estimated_sbu(dependency_sect, init_system_);
        node.estimated_disk_mb = extract_estimated_disk_mb(dependency_sect, init_system_);
    }
    node.needs_network = needs_internet_for_build(dependency_sect, init_system_);
    extract_kernel_options(section, init_system_, node.kernel_options, node.kernel_option_refs);
    const bool include_external_links =
        policy_->include_external_dependency_links(static_cast<bool>(pkg_sect));
    node.dependencies.required =
        extract_dep_links(dependency_sect, "required", init_system_, include_external_links);
    node.dependencies.recommended =
        extract_dep_links(dependency_sect, "recommended", init_system_, include_external_links);
    node.dependencies.optional =
        extract_dep_links(dependency_sect, "optional", init_system_, include_external_links);
    // Links marked role="runtime" ("Required/Optional (Postinstall)") must
    // be installed *after* the package; keeping them as build-time edges
    // creates artificial cycles such as cups -> cups-filters -> cups.
    node.dependencies.runtime_required =
        extract_dep_links(dependency_sect, "required", init_system_, include_external_links, true);
    node.dependencies.runtime_recommended = extract_dep_links(
        dependency_sect, "recommended", init_system_, include_external_links, true);
    node.dependencies.runtime_optional =
        extract_dep_links(dependency_sect, "optional", init_system_, include_external_links, true);
    if (pkg_sect)
    {
        node.artifacts = extract_artifacts(pkg_sect, init_system_);
        node.dependency_sections = extract_dependency_section_links(pkg_sect, init_system_);
    }
    else if (is_init_script_package_id(node.xml_id))
    {
        // "BLFS Systemd Units" / "BLFS Boot Scripts" pages have no package
        // overview; their tarball is listed in the page body.
        node.artifacts = extract_artifacts(section, init_system_);
    }

    pugi::xml_node download_sect;
    if (section_name == "sect1")
    {
        for (const pugi::xml_node candidate : section.children("sect2"))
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
        for (const pugi::xml_node candidate : section.children())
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

    std::vector<pugi::xml_node> installation_sections;
    if (section.attribute("role").as_string() == std::string_view("installation"))
    {
        installation_sections.push_back(section);
    }
    else if (section_name == "sect1")
    {
        for (const pugi::xml_node candidate : section.children())
        {
            // The "Downloading ..." section is collected separately as
            // download steps; treating it as an installation section too
            // would replay its commands (including wget) inside the
            // network-isolated sandbox.
            if (!is_section_element(candidate.name()) ||
                !matches_revision(candidate, init_system_) || candidate == download_sect)
                continue;

            const std::string_view role =
                policy_->canonical_section_role(candidate.attribute("role").as_string());
            // Like jhalfs: the Qt prefix setup (`export QT6PREFIX=...`) and
            // the package's configuration belong to its build.
            // A boot-script/unit subsection with an id is merged into the
            // package on its own (see load_book_directory()).
            std::string init_page;
            const bool merged_init_section =
                !candidate.attribute("id").empty() &&
                is_init_script_section(candidate, init_system_, init_page);
            if (role == "installation" || role == "qt5-prefix" || role == "qt6-prefix" ||
                (role == "configuration" && !pkg_sect.empty() && !merged_init_section))
            {
                installation_sections.push_back(candidate);
                continue;
            }
            if (!role.empty())
                continue;

            const pugi::xpath_node_set userinputs = candidate.select_nodes(".//screen/userinput");
            const bool has_active_userinput =
                std::ranges::any_of(userinputs, [&](const pugi::xpath_node &userinput)
                                    { return matches_revision(userinput.node(), init_system_); });
            if (has_active_userinput)
                installation_sections.push_back(candidate);
        }

        if (installation_sections.empty())
        {
            for (const pugi::xpath_node candidate :
                 section.select_nodes(".//*[@role='installation']"))
            {
                if (matches_revision(candidate.node(), init_system_))
                    installation_sections.push_back(candidate.node());
            }
        }
    }
    else
    {
        for (const pugi::xpath_node candidate : section.select_nodes(".//*[@role='installation']"))
        {
            if (matches_revision(candidate.node(), init_system_))
                installation_sections.push_back(candidate.node());
        }
    }
    if (installation_sections.empty())
    {
        for (const pugi::xml_node candidate : section.children())
        {
            if (!is_section_element(candidate.name()) || !candidate.attribute("role").empty() ||
                !matches_revision(candidate, init_system_))
                continue;
            std::string title;
            collect_text_recursive(candidate.child("title"), init_system_, title);
            if (title.starts_with("Installation") || title.starts_with("Installing"))
            {
                installation_sections.push_back(candidate);
                break;
            }
        }
    }

    std::string download_directory;
    std::vector<BuildStep> download_steps;
    if (download_sect)
    {
        static const std::regex download_directory_pattern(
            R"(mkdir(?:\s+-[[:alpha:]]+)*\s+([[:alnum:]_.-]+)\s*&&\s*cd\s+\1\b)");
        std::string download_commands;
        for (const pugi::xpath_node uinput : download_sect.select_nodes(".//screen/userinput"))
        {
            const pugi::xml_node ui_node = uinput.node();
            if (!matches_revision(ui_node, init_system_))
                continue;
            collect_text_recursive(ui_node, init_system_, download_commands);
            download_commands.push_back('\n');
        }
        std::smatch match;
        if (std::regex_search(download_commands, match, download_directory_pattern))
            download_directory = match[1].str();

        download_steps = collect_section_steps(download_sect, "", node);
        strip_noninteractive_wrappers(download_steps);
    }

    std::vector<BuildStep> installation_steps;
    if (!installation_sections.empty() || !pkg_sect)
    {
        const std::string command_prefix =
            download_directory.empty() ? "" : "cd /sources/" + download_directory + " &&\n";
        if (installation_sections.empty())
            installation_sections.push_back(section);
        for (const pugi::xml_node &installation_section : installation_sections)
        {
            std::vector<BuildStep> steps =
                collect_section_steps(installation_section, command_prefix, node);
            installation_steps.insert(installation_steps.end(),
                                      std::make_move_iterator(steps.begin()),
                                      std::make_move_iterator(steps.end()));
        }
        strip_noninteractive_wrappers(installation_steps);
    }

    // ------------------------------------------------------------------
    // Grouped pages: one page that builds many packages in a loop (Xorg
    // Libraries/Applications/Fonts/Legacy, XCB Utilities, KDE Frameworks,
    // Plasma, GStreamer, Vulkan-SDK, ...). Each loop is split into one
    // resumable, individually selectable step per member package.
    // ------------------------------------------------------------------
    std::vector<GroupedPackageList> package_lists;
    for (const auto *steps : {&download_steps, &installation_steps})
    {
        for (const BuildStep &step : *steps)
        {
            for (const std::string &command : step.commands)
            {
                for (GroupedPackageList &list : parse_package_lists(command))
                    package_lists.push_back(std::move(list));
            }
        }
    }
    std::string download_commands_text;
    for (const BuildStep &step : download_steps)
    {
        for (const std::string &command : step.commands)
            download_commands_text += command + "\n";
    }
    std::string download_base_url = find_download_base_url(download_commands_text);
    if (download_base_url.empty() && pkg_sect)
    {
        for (const pugi::xpath_node link :
             pkg_sect.select_nodes(".//itemizedlist/listitem/para/ulink"))
        {
            const pugi::xml_node ulink = link.node();
            if (!matches_revision(ulink, init_system_) || is_in_admonition(ulink, pkg_sect))
                continue;
            const std::string url = ulink.attribute("url").as_string();
            if (url.ends_with('/'))
            {
                download_base_url = url;
                break;
            }
        }
    }

    std::vector<GroupLoop> loops;
    for (std::size_t index = 0; index < installation_steps.size(); ++index)
    {
        if (installation_steps[index].commands.size() != 1)
            continue;
        if (std::optional<GroupLoop> loop = detect_group_loop(
                installation_steps[index].commands.front(), package_lists, node.artifacts))
        {
            loop->step_index = index;
            loops.push_back(std::move(*loop));
        }
    }
    const bool contiguous_loops =
        !loops.empty() && loops.back().step_index - loops.front().step_index + 1 == loops.size();

    if (contiguous_loops)
    {
        for (size_t i = 0; i < download_steps.size(); ++i)
        {
            download_steps[i].resume_unit = "download:" + std::to_string(i);
            node.steps.push_back(std::move(download_steps[i]));
        }
        for (size_t i = 0; i < loops.front().step_index; ++i)
        {
            installation_steps[i].resume_unit = "setup:" + std::to_string(i);
            node.steps.push_back(std::move(installation_steps[i]));
        }
        for (size_t phase = 0; phase < loops.size(); ++phase)
        {
            const GroupLoop &loop = loops[phase];
            const BuildStep &template_step = installation_steps[loop.step_index];
            for (const GroupLoopItem &item : loop.items)
            {
                BuildStep package_step;
                package_step.role = template_step.role;
                package_step.allow_failure = template_step.allow_failure;
                package_step.resume_unit =
                    "package:" + item.unit +
                    (phase == 0 ? "" : ":phase-" + std::to_string(phase + 1));
                package_step.commands.push_back(
                    render_group_loop_item(template_step.commands.front(), loop, item));
                node.steps.push_back(std::move(package_step));
            }
        }

        // Source artifacts for list-based members; files already known
        // from the package overview keep their recorded checksums.
        std::unordered_set<std::string> known_files;
        for (const SourceArtifact &artifact : node.artifacts)
            known_files.insert(artifact.filename);
        for (const GroupLoop &loop : loops)
        {
            for (const GroupLoopItem &item : loop.items)
            {
                if (item.list_path.empty())
                    continue;
                const std::string filename = item.list_path.substr(item.list_path.rfind('/') + 1);
                if (!known_files.insert(filename).second)
                    continue;
                SourceArtifact artifact;
                artifact.filename = filename;
                if (!download_base_url.empty())
                    artifact.url = download_base_url + item.url_path;
                if (!item.md5.empty())
                {
                    artifact.hash_algo = "md5";
                    artifact.checksum = item.md5;
                }
                node.artifacts.push_back(std::move(artifact));
            }
        }

        for (size_t i = loops.back().step_index + 1; i < installation_steps.size(); ++i)
        {
            installation_steps[i].resume_unit = "finish:" + std::to_string(i);
            node.steps.push_back(std::move(installation_steps[i]));
        }
    }
    else
    {
        node.steps.insert(node.steps.end(), std::make_move_iterator(download_steps.begin()),
                          std::make_move_iterator(download_steps.end()));
        node.steps.insert(node.steps.end(), std::make_move_iterator(installation_steps.begin()),
                          std::make_move_iterator(installation_steps.end()));
    }

    std::erase_if(node.artifacts, [](const SourceArtifact &artifact)
                  { return artifact.filename.empty() && artifact.url.empty(); });
    // Boot scripts / systemd units installed from the shared BLFS tarball
    // inside the package's configuration text (no own subsection id),
    // e.g. "make install-kea-dhcpd" next to a link to the units page.
    // Subsections with an id are merged by load_book_directory().
    if (pkg_sect && !node.steps.empty())
    {
        static const std::regex unit_command(
            R"(^\s*(make\s+install-[A-Za-z0-9_.+-]+|systemctl\s+(--global\s+)?enable\b[^\n]*)\s*$)");
        std::vector<pugi::xml_node> scanned_parents;
        for (const pugi::xpath_node match :
             section.select_nodes(".//xref[@linkend] | .//ulink[@url]"))
        {
            const pugi::xml_node xref = match.node();
            const std::string page = init_script_page_of(xref);
            if (page.empty())
                continue;
            pugi::xml_node parent = xref.parent();
            bool active = true;
            while (parent && parent != section && !is_section_element(parent.name()))
            {
                active = active && matches_revision(parent, init_system_);
                parent = parent.parent();
            }
            if (!active || !matches_revision(xref, init_system_) || !parent || parent == section ||
                !matches_revision(parent, init_system_) || !parent.attribute("id").empty() ||
                std::string_view(parent.attribute("role").as_string()) == "installation" ||
                std::ranges::find(scanned_parents, parent) != scanned_parents.end())
                continue;
            scanned_parents.push_back(parent);
            for (const pugi::xml_node child : parent.children("screen"))
            {
                const pugi::xml_node userinput = child.child("userinput");
                if (!userinput || !matches_revision(child, init_system_) ||
                    !matches_revision(userinput, init_system_) ||
                    std::string_view(child.attribute("role").as_string()) == "nodump")
                    continue;
                std::string command = trim_text(
                    render_userinput_commands(userinput, init_system_, placeholder_values()));
                if (!std::regex_match(command, unit_command))
                    continue;
                // The configuration section may already hold the same
                // `systemctl enable`; keep only this init-script step.
                std::erase_if(node.steps,
                              [&](const BuildStep &existing)
                              {
                                  return existing.role != CommandRole::PostInstall &&
                                         existing.commands.size() == 1 &&
                                         trim_text(existing.commands.front()).ends_with(command);
                              });
                BuildStep step;
                step.role = CommandRole::PostInstall;
                step.commands.push_back(std::move(command));
                step.resume_unit = "init:" + page;
                node.steps.push_back(std::move(step));
            }
        }
    }
    if (base_page_without_package)
        guard_account_removals(node.steps);
    // `role="dummy"` pages only hold a link target for the book's navigation.
    if (std::string_view(section.attribute("role").as_string()) == "dummy")
        node.steps.clear();
    node.buildable = !node.steps.empty();
    return node;
}

/// @brief Loads and parses package content from a book directory.
///
/// @param book_root Root directory of the checked-out book.
/// @return Parsed package and build-section nodes.
/// @throws std::runtime_error If a required XML file cannot be opened or parsed.
std::vector<PackageNode>
BookLoader::load_book_directory(const std::filesystem::path &book_root) const
{
    std::vector<PackageNode> results;

    if (!std::filesystem::exists(book_root))
        return results;

    warnings_.clear();
    const std::vector<OverlayPage> overlay_pages = read_overlay_pages(overrides_.overlay_dirs);
    std::map<std::string, std::string> pinned = overrides_.entities;
    for (auto &[name, value] : overlay_entities(overrides_.overlay_dirs, book_root, init_system_))
        pinned.insert_or_assign(name, std::move(value));

    EntityResolver entities;
    entities.set_init_system(init_system_);
    for (const auto &[name, value] : pinned)
        entities.pin_entity(name, value);
    entities.load_book_entities(book_root);
    // Pages kept at the book's values (such as the Chapter 5 kernel headers) get
    // their own entities without the pins.
    std::optional<EntityResolver> book_value_entities;
    if (!overrides_.entities.empty() && !overrides_.book_value_pages.empty())
    {
        book_value_entities.emplace();
        book_value_entities->set_init_system(init_system_);
        book_value_entities->load_book_entities(book_root);
    }
    std::unordered_set<std::string> known_node_ids;

    const auto load_file = [&](const OrderedBookFile &file, const EntityResolver &file_entities,
                               const std::string &page_xml)
    {
        const std::filesystem::path &path = file.path;
        const std::vector<std::string> &menu_path = file.menu_path;
        const std::string expanded = expand_installation_xincludes(page_xml, path, file_entities);

        const std::filesystem::path canonical_root =
            std::filesystem::weakly_canonical(file.root.empty() ? book_root : file.root);
        const std::filesystem::path canonical_path = std::filesystem::weakly_canonical(path);
        const std::string relative =
            canonical_path.lexically_relative(canonical_root).generic_string();
        const std::filesystem::path relative_path(relative);
        const ExecContext ctx = policy_->default_context(relative_path);

        std::optional<std::size_t> file_package_index;
        if (auto pkg = parse_package_xml(expanded, ctx))
        {
            if (!menu_path.empty())
                pkg->menu_path = menu_path;
            if (!policy_->is_buildable(relative_path))
            {
                pkg->steps.clear();
                pkg->manual_placeholders.clear();
                pkg->user_placeholders.clear();
                pkg->buildable = false;
            }
            known_node_ids.insert(pkg->node_id);
            if (pkg->buildable && pkg->auto_schedule)
                file_package_index = results.size();
            results.push_back(std::move(*pkg));
        }

        pugi::xml_document catalog_doc;
        if (catalog_doc.load_string(expanded.c_str()))
        {
            const std::string prefix = policy_->node_prefix();
            for (const pugi::xpath_node id_node : catalog_doc.select_nodes("//*[@id]"))
            {
                const pugi::xml_node node = id_node.node();
                if (!matches_revision(node, init_system_))
                    continue;
                const std::string id = node.attribute("id").as_string();
                if (id.empty())
                    continue;
                const std::string node_id = prefix + id;
                if (known_node_ids.contains(node_id))
                    continue;

                std::optional<PackageNode> section;
                if (is_section_element(node.name()))
                {
                    std::ostringstream serialized;
                    bool included_installation = false;
                    if (std::string_view(node.attribute("role").as_string()) == "package")
                    {
                        pugi::xml_document combined_doc;
                        pugi::xml_node combined_section = combined_doc.append_child("sect1");
                        combined_section.append_attribute("id") = id.c_str();
                        if (const pugi::xml_node title = node.child("title"))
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

                std::string init_source_page;
                if (section && file_package_index && section->buildable &&
                    !section->steps.empty() && is_section_element(node.name()) &&
                    is_init_script_section(node, init_system_, init_source_page))
                {
                    // A package's "Systemd Unit" / "Boot Script" subsection
                    // is part of installing that package, not a separate menu
                    // entry: append it to the package instead.
                    for (BuildStep &step : section->steps)
                    {
                        step.resume_unit = "init:" + init_source_page;
                        results[*file_package_index].steps.push_back(std::move(step));
                    }
                    PackageNode &package = results[*file_package_index];
                    for (const auto &[from, into] :
                         {std::pair{&section->manual_placeholders, &package.manual_placeholders},
                          std::pair{&section->user_placeholders, &package.user_placeholders}})
                    {
                        for (const std::string &placeholder : *from)
                        {
                            if (std::ranges::find(*into, placeholder) == into->end())
                                into->push_back(placeholder);
                        }
                    }
                    section->steps.clear();
                    section->buildable = false;
                    section->auto_schedule = false;
                }
                if (section)
                {
                    if (!policy_->is_buildable(relative_path))
                    {
                        section->steps.clear();
                        section->manual_placeholders.clear();
                        section->user_placeholders.clear();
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
                reference.book = policy_->book_source();
                reference.buildable = false;
                reference.auto_schedule = false;
                results.push_back(std::move(reference));
            }
        }
    };
    // Overlay pages replace the book's pages of the same id and are read after the
    // book, under the book's chapter for their directory.
    std::map<std::string, const OverlayPage *> overlay_by_id;
    for (const OverlayPage &page : overlay_pages)
    {
        if (!page.id.empty() && !overlay_by_id.emplace(page.id, &page).second)
            warnings_.push_back("BLFS overlay page " + page.path.string() + " repeats the id '" +
                                page.id + "' of " + overlay_by_id.at(page.id)->path.string() +
                                "; it is ignored");
    }
    std::map<std::filesystem::path, std::vector<std::string>> book_menus;
    const std::filesystem::path canonical_book_root = std::filesystem::weakly_canonical(book_root);
    const auto visit_page = [&](const OrderedBookFile &file, const EntityResolver &file_entities,
                                const std::string &page_xml)
    {
        if (!overlay_pages.empty())
        {
            std::vector<std::string> &menu =
                book_menus[file.path.parent_path().lexically_relative(canonical_book_root)];
            if (file.menu_path.size() > menu.size())
                menu = file.menu_path;
            const auto replaced = overlay_by_id.find(page_section_id(page_xml));
            if (replaced != overlay_by_id.end() && !replaced->first.empty())
            {
                warnings_.push_back("BLFS overlay page " + replaced->second->path.string() +
                                    " replaces the book's page '" + replaced->first + "'");
                return;
            }
        }
        load_file(file, file_entities, page_xml);
    };
    visit_book_files(book_root, entities, init_system_, visit_page,
                     book_value_entities ? &*book_value_entities : nullptr,
                     overrides_.book_value_pages);
    for (const OverlayPage &page : overlay_pages)
    {
        if (!page.id.empty() && overlay_by_id.at(page.id) != &page)
            continue;
        EntityResolver page_entities = entities;
        page_entities.load_inline_doctype(page.raw_xml, page.path.parent_path());
        load_file(OrderedBookFile{.path = page.path,
                                  .menu_path = overlay_menu_path(page, book_menus),
                                  .root = page.root},
                  page_entities, page_entities.expand(page.raw_xml));
    }

    std::unordered_map<std::string, SourceArtifact> init_script_tarballs;
    for (const PackageNode &candidate : results)
    {
        if (!is_init_script_package_id(candidate.xml_id))
            continue;
        const auto tarball =
            std::ranges::find_if(candidate.artifacts, [](const SourceArtifact &artifact)
                                 { return !artifact.is_patch && !artifact.filename.empty(); });
        if (tarball != candidate.artifacts.end())
            init_script_tarballs.emplace(candidate.xml_id, *tarball);
    }
    // GLFS/SLFS link BLFS' pages instead of carrying their own; build the
    // tarball location from the version entity the book does define.
    for (const auto &[page, entity, url_root, stem] : std::array<std::array<std::string, 4>, 2>{
             {{"bootscripts", "blfs-bootscripts-version",
               "https://anduin.linuxfromscratch.org/BLFS/blfs-bootscripts/", "blfs-bootscripts-"},
              {"systemd-units", "systemd-units-version",
               "https://www.linuxfromscratch.org/blfs/downloads/systemd/", "blfs-systemd-units-"}}})
    {
        if (init_script_tarballs.contains(page))
            continue;
        const std::string reference = "&" + entity + ";";
        const std::string version = entities.expand(reference);
        if (version == reference || version.empty())
            continue;
        SourceArtifact artifact;
        artifact.filename = stem + version + ".tar.xz";
        artifact.url = url_root + artifact.filename;
        init_script_tarballs.emplace(page, std::move(artifact));
    }
    const std::string default_init_page =
        init_system_ == "systemd" ? "systemd-units" : "bootscripts";
    for (PackageNode &package : results)
    {
        // Configuration pages without any source of their own (e.g. BLFS'
        // git server setup) run "make install-<unit>" straight from the
        // init-script tarball; treat those commands as init steps too.
        const bool has_own_source = std::ranges::any_of(
            package.artifacts, [](const SourceArtifact &artifact) { return !artifact.is_patch; });
        if (package.buildable && !has_own_source && !is_init_script_package_id(package.xml_id))
        {
            static const std::regex bare_make_install(R"(^\s*make\s+install-\S+\s*$)");
            static const std::regex bare_service_control(
                R"(^\s*(/etc/rc\.d/init\.d/\S+|systemctl|service)\s+(start|restart|reload|stop|try-restart)\s+\S+\s*$)");
            const bool has_init_install = std::ranges::any_of(
                package.steps,
                [](const BuildStep &step)
                {
                    return step.commands.size() == 1 &&
                           std::regex_search(step.commands.front(), bare_make_install);
                });
            for (BuildStep &step : package.steps)
            {
                if (has_init_install && step.resume_unit.empty() && step.commands.size() == 1 &&
                    (std::regex_search(step.commands.front(), bare_make_install) ||
                     std::regex_search(step.commands.front(), bare_service_control)))
                    step.resume_unit = "init:" + default_init_page;
            }
        }
        const bool has_resume_units = std::ranges::any_of(
            package.steps, [](const BuildStep &step)
            { return !step.resume_unit.empty() && !step.resume_unit.starts_with("init:"); });
        // Starting, stopping, or reloading a service only makes sense on
        // the running target system, never inside the build sandbox.
        static const std::regex service_control(
            R"((^|\n|&&|;)\s*(/etc/rc\.d/init\.d/\S+|systemctl|service|rc-service)\s+(\S+\s+)?(start|restart|reload|stop|try-restart)\b)");
        std::erase_if(package.steps,
                      [](const BuildStep &step)
                      {
                          return step.resume_unit.starts_with("init:") &&
                                 std::ranges::any_of(
                                     step.commands, [](const std::string &command)
                                     { return std::regex_search(command, service_control); });
                      });
        for (std::size_t index = 0; index < package.steps.size(); ++index)
        {
            BuildStep &step = package.steps[index];
            if (!step.resume_unit.starts_with("init:"))
                continue;
            const auto tarball = init_script_tarballs.find(step.resume_unit.substr(5));
            bool uses_tarball = false;
            for (std::string &command : step.commands)
            {
                static const std::regex make_install(R"((^|\n)\s*make\s+install-)");
                if (tarball != init_script_tarballs.end() &&
                    std::regex_search(command, make_install))
                {
                    command = wrap_init_script_command(command, tarball->second.filename);
                    uses_tarball = true;
                }
            }
            const bool only_enables =
                std::ranges::all_of(step.commands, [](const std::string &command)
                                    { return trim_text(command).starts_with("systemctl "); });
            step.role = CommandRole::PostInstall;
            // Enabling a service is a convenience; never fail the package on it.
            step.allow_failure = step.allow_failure || only_enables;
            step.resume_unit =
                has_resume_units ? "finish:init-" + std::to_string(index) : std::string();
            if (uses_tarball &&
                std::ranges::none_of(package.artifacts, [&](const SourceArtifact &artifact)
                                     { return artifact.filename == tarball->second.filename; }))
                package.artifacts.push_back(tarball->second);
        }
    }

    if (policy_->uses_material_artifact_pages())
        merge_material_artifacts_split(results, book_root, entities,
                                       book_value_entities ? &*book_value_entities : nullptr,
                                       overrides_.book_value_pages, init_system_);
    apply_artifact_overrides(results, overrides_.artifacts, overrides_.book_value_pages);
    for (PackageNode &node : results)
        if (node.xml_id == "make-ca")
            static_cast<void>(book_artifact_helpers::stage_make_ca_certdata(node));

    std::unordered_map<std::string, const PackageNode *> nodes_by_id;
    for (const auto &node : results)
        nodes_by_id.emplace(node.node_id, &node);

    const std::string book_prefix = policy_->node_prefix();
    for (auto &node : results)
    {
        for (const auto &dependency_section : node.dependency_sections)
        {
            const std::string node_id = dependency_section.find(':') == std::string::npos
                                            ? book_prefix + dependency_section
                                            : dependency_section;
            const auto section = nodes_by_id.find(node_id);
            if (section == nodes_by_id.end() || section->second->buildable)
                continue;

            const auto &section_dependencies = section->second->dependencies;
            if (section_dependencies.required.empty() && section_dependencies.recommended.empty() &&
                section_dependencies.optional.empty() &&
                section_dependencies.runtime_required.empty() &&
                section_dependencies.runtime_recommended.empty() &&
                section_dependencies.runtime_optional.empty())
                continue;

            const auto append =
                [](std::vector<std::string> &destination, const std::vector<std::string> &source)
            {
                destination.insert(destination.end(), source.begin(), source.end());
            };
            append(node.dependencies.runtime_required, section_dependencies.runtime_required);
            append(node.dependencies.runtime_recommended, section_dependencies.runtime_recommended);
            append(node.dependencies.runtime_optional, section_dependencies.runtime_optional);

            node.dependencies.required.insert(node.dependencies.required.end(),
                                              section_dependencies.required.begin(),
                                              section_dependencies.required.end());
            node.dependencies.recommended.insert(node.dependencies.recommended.end(),
                                                 section_dependencies.recommended.begin(),
                                                 section_dependencies.recommended.end());
            node.dependencies.optional.insert(node.dependencies.optional.end(),
                                              section_dependencies.optional.begin(),
                                              section_dependencies.optional.end());
        }
        node.dependency_sections.clear();
    }
    resolve_kernel_option_references(results);
    return results;
}

} // namespace alfs::parser
