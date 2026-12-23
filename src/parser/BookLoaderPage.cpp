#include "alfs/core/BuildStep.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/KernelOptionScreen.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BookLoaderDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;

namespace
{
using book_artifact_helpers::trim_text;
using docbook_xml::collect_text_recursive;
using docbook_xml::is_in_admonition;
using docbook_xml::matches_revision;
} // namespace

using namespace detail;

namespace
{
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

/// @brief Lets the copies and moves of a page's steps overwrite without asking.
///
/// @details Applies command_markup::drop_overwrite_prompt() to every command,
/// so the kernel page's `cp -iv` into `/boot` also works when the kernel is
/// rebuilt on a finished system.
///
/// @param steps Steps of a page.
/// @throws None.
void drop_overwrite_prompts(std::vector<BuildStep> &steps)
{
    for (BuildStep &step : steps)
    {
        for (std::string &command : step.commands)
            command = command_markup::drop_overwrite_prompt(command);
    }
}

/// @brief Reads the HTML file name a page's `dbhtml` processing instruction gives.
/// @param section Page section whose `<?dbhtml filename="..."?>` is read.
/// @param xml_id Id of the page.
/// @return The file name without `.html`, or an empty string when the instruction
///         names none or the page's id.
/// @throws None.
std::string dbhtml_page_name(const pugi::xml_node &section, const std::string &xml_id)
{
    for (const pugi::xml_node child : section.children())
    {
        if (child.type() != pugi::node_pi || std::string_view(child.name()) != "dbhtml")
            continue;
        static const std::regex filename_pattern(R"(filename\s*=\s*["']([^"'/]+)\.html?["'])");
        std::smatch match;
        const std::string value = child.value();
        if (std::regex_search(value, match, filename_pattern) && match[1].str() != xml_id)
            return match[1].str();
        break;
    }
    return {};
}

/// @brief Finds a page's package overview section (`role="package"`).
/// @details The page itself, else its first child section with that role, else, on
/// pages other than `sect1`, any descendant with it.
/// @param section Page section.
/// @return The package overview section, or an empty node.
/// @throws None.
pugi::xml_node find_package_section(const pugi::xml_node &section)
{
    const std::string_view section_name = section.name();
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
    return pkg_sect;
}

/// @brief Finds the directory a page's download commands create and enter
/// (`mkdir NAME && cd NAME`).
/// @param download_sect Download section of the page.
/// @param init_system Init system whose revisions are active.
/// @return The directory name, or an empty string.
/// @throws None.
std::string download_directory_of(const pugi::xml_node &download_sect, std::string_view init_system)
{
    static const std::regex download_directory_pattern(
        R"(mkdir(?:\s+-[[:alpha:]]+)*\s+([[:alnum:]_.-]+)\s*&&\s*cd\s+\1\b)");
    std::string download_commands;
    for (const pugi::xpath_node uinput : download_sect.select_nodes(".//screen/userinput"))
    {
        const pugi::xml_node ui_node = uinput.node();
        if (!matches_revision(ui_node, init_system))
            continue;
        collect_text_recursive(ui_node, init_system, download_commands);
        download_commands.push_back('\n');
    }
    std::smatch match;
    if (std::regex_search(download_commands, match, download_directory_pattern))
        return match[1].str();
    return {};
}

/// @brief Collects the package lists that the commands of a grouped page write.
/// @param download_steps Download steps of the page.
/// @param installation_steps Installation steps of the page.
/// @return The lists in step and command order.
/// @throws None.
std::vector<GroupedPackageList>
grouped_package_lists(const std::vector<BuildStep> &download_steps,
                      const std::vector<BuildStep> &installation_steps)
{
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
    return package_lists;
}

/// @brief Finds the base URL that a grouped page downloads its member archives from.
/// @details The download commands name it (`wget -B URL`, `url=URL`); else it is the
/// first active link ending in `/` in the lists of the package overview.
/// @param download_steps Download steps of the page.
/// @param pkg_sect Package overview section, or an empty node.
/// @param init_system Init system whose revisions are active.
/// @return The base URL, or an empty string.
/// @throws None.
std::string group_download_base_url(const std::vector<BuildStep> &download_steps,
                                    const pugi::xml_node &pkg_sect, std::string_view init_system)
{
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
            if (!matches_revision(ulink, init_system) || is_in_admonition(ulink, pkg_sect))
                continue;
            const std::string url = ulink.attribute("url").as_string();
            if (url.ends_with('/'))
            {
                download_base_url = url;
                break;
            }
        }
    }
    return download_base_url;
}

/// @brief Finds the installation steps of a grouped page that build its members in a loop.
/// @param installation_steps Installation steps of the page.
/// @param package_lists Package lists the page's commands write.
/// @param artifacts Source artifacts already known for the page.
/// @return The loops with their step indexes, in step order.
/// @throws None.
std::vector<GroupLoop> find_group_loops(const std::vector<BuildStep> &installation_steps,
                                        const std::vector<GroupedPackageList> &package_lists,
                                        const std::vector<SourceArtifact> &artifacts)
{
    std::vector<GroupLoop> loops;
    for (std::size_t index = 0; index < installation_steps.size(); ++index)
    {
        if (installation_steps[index].commands.size() != 1)
            continue;
        if (std::optional<GroupLoop> loop = detect_group_loop(
                installation_steps[index].commands.front(), package_lists, artifacts))
        {
            loop->step_index = index;
            loops.push_back(std::move(*loop));
        }
    }
    return loops;
}

/// @brief Adds a grouped page's steps up to its last loop: the downloads, the setup steps,
/// and one resumable step per member package and loop.
/// @param node Package whose steps grow.
/// @param download_steps Download steps, moved into the node as `download:` units.
/// @param installation_steps Installation steps; those before the first loop are moved
///        into the node as `setup:` units, and the loops are read as templates.
/// @param loops Contiguous loops of the installation steps.
/// @throws None.
void add_loop_steps(PackageNode &node, std::vector<BuildStep> &download_steps,
                    std::vector<BuildStep> &installation_steps, const std::vector<GroupLoop> &loops)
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
                "package:" + item.unit + (phase == 0 ? "" : ":phase-" + std::to_string(phase + 1));
            package_step.commands.push_back(
                render_group_loop_item(template_step.commands.front(), loop, item));
            node.steps.push_back(std::move(package_step));
        }
    }
}

/// @brief Adds the source artifacts of a grouped page's list-based members.
/// @details Files already known from the package overview keep their recorded checksums.
/// @param node Package whose artifacts grow.
/// @param loops Loops of the page.
/// @param download_base_url Base URL of the member archives, or an empty string.
/// @throws None.
void add_list_artifacts(PackageNode &node, const std::vector<GroupLoop> &loops,
                        const std::string &download_base_url)
{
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
}

/// @brief Adds a page's download and installation steps to its node.
///
/// @details Grouped pages: one page that builds many packages in a loop (Xorg
/// Libraries/Applications/Fonts/Legacy, XCB Utilities, KDE Frameworks, Plasma, GStreamer,
/// Vulkan-SDK, ...). Each loop is split into one resumable, individually selectable step
/// per member package; the steps after the loops become `finish:` units. Without
/// contiguous loops, the steps are added as they are.
///
/// @param node Package whose steps and artifacts grow.
/// @param pkg_sect Package overview section, or an empty node.
/// @param download_steps Download steps of the page.
/// @param installation_steps Installation steps of the page.
/// @param init_system Init system whose revisions are active.
/// @throws None.
void add_page_steps(PackageNode &node, const pugi::xml_node &pkg_sect,
                    std::vector<BuildStep> download_steps,
                    std::vector<BuildStep> installation_steps, std::string_view init_system)
{
    const std::vector<GroupedPackageList> package_lists =
        grouped_package_lists(download_steps, installation_steps);
    const std::string download_base_url =
        group_download_base_url(download_steps, pkg_sect, init_system);
    const std::vector<GroupLoop> loops =
        find_group_loops(installation_steps, package_lists, node.artifacts);
    const bool contiguous_loops =
        !loops.empty() && loops.back().step_index - loops.front().step_index + 1 == loops.size();

    if (contiguous_loops)
    {
        add_loop_steps(node, download_steps, installation_steps, loops);
        add_list_artifacts(node, loops, download_base_url);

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
}
} // namespace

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
    node.html_name = dbhtml_page_name(section, node.xml_id);

    std::string title_text;
    if (const pugi::xml_node title_node = section.child("title"))
    {
        collect_text_recursive(title_node, init_system_, title_text);
    }
    node.name = std::move(title_text);

    const pugi::xml_node pkg_sect = find_package_section(section);
    node.auto_schedule = static_cast<bool>(pkg_sect) || policy_->auto_schedules_page(node.xml_id);
    // A page the base system runs without a package (BookPolicy::auto_schedules_page())
    // builds and installs nothing of its own, and it runs again on a finished system
    // whenever an earlier base package is rebuilt.
    const bool base_page_without_package = !pkg_sect && node.auto_schedule;
    read_package_overview(section, pkg_sect, base_page_without_package, node);

    const pugi::xml_node download_sect = find_download_section(section);
    std::vector<pugi::xml_node> installation_sections =
        find_installation_sections(section, pkg_sect, download_sect);
    std::string download_directory;
    std::vector<BuildStep> download_steps;
    if (download_sect)
    {
        download_directory = download_directory_of(download_sect, init_system_);
        download_steps = collect_section_steps(download_sect, "", node);
        strip_noninteractive_wrappers(download_steps);
    }
    std::vector<BuildStep> installation_steps = collect_installation_steps(
        section, pkg_sect, std::move(installation_sections), download_directory, node);
    add_page_steps(node, pkg_sect, std::move(download_steps), std::move(installation_steps),
                   init_system_);

    std::erase_if(node.artifacts, [](const SourceArtifact &artifact)
                  { return artifact.filename.empty() && artifact.url.empty(); });
    // Boot scripts / systemd units installed from the shared BLFS tarball
    // inside the package's configuration text (no own subsection id),
    // e.g. "make install-kea-dhcpd" next to a link to the units page.
    // Subsections with an id are merged by load_book_directory().
    if (pkg_sect && !node.steps.empty())
        add_init_script_steps(section, node);
    drop_overwrite_prompts(node.steps);
    if (base_page_without_package)
        guard_account_removals(node.steps);
    // `role="dummy"` pages only hold a link target for the book's navigation.
    if (std::string_view(section.attribute("role").as_string()) == "dummy")
        node.steps.clear();
    node.buildable = !node.steps.empty();
    return node;
}

void BookLoader::read_package_overview(const pugi::xml_node &section,
                                       const pugi::xml_node &pkg_sect,
                                       bool base_page_without_package, PackageNode &node) const
{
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
}

pugi::xml_node BookLoader::find_download_section(const pugi::xml_node &section) const
{
    const std::string_view section_name = section.name();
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
    return download_sect;
}

std::vector<pugi::xml_node>
BookLoader::find_installation_sections(const pugi::xml_node &section,
                                       const pugi::xml_node &pkg_sect,
                                       const pugi::xml_node &download_sect) const
{
    const std::string_view section_name = section.name();
    std::vector<pugi::xml_node> installation_sections;
    if (section.attribute("role").as_string() == std::string_view("installation"))
    {
        installation_sections.push_back(section);
    }
    else if (section_name == "sect1")
    {
        installation_sections = sect1_installation_sections(section, pkg_sect, download_sect);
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
    return installation_sections;
}

std::vector<pugi::xml_node>
BookLoader::sect1_installation_sections(const pugi::xml_node &section,
                                        const pugi::xml_node &pkg_sect,
                                        const pugi::xml_node &download_sect) const
{
    std::vector<pugi::xml_node> installation_sections;
    for (const pugi::xml_node candidate : section.children())
    {
        // The "Downloading ..." section is collected separately as
        // download steps; treating it as an installation section too
        // would replay its commands (including wget) inside the
        // network-isolated sandbox.
        if (!is_section_element(candidate.name()) || !matches_revision(candidate, init_system_) ||
            candidate == download_sect)
            continue;

        const std::string_view role =
            policy_->canonical_section_role(candidate.attribute("role").as_string());
        // Like jhalfs: the Qt prefix setup (`export QT6PREFIX=...`) and
        // the package's configuration belong to its build.
        // A boot-script/unit subsection with an id is merged into the
        // package on its own (see load_book_directory()).
        std::string init_page;
        const bool merged_init_section = !candidate.attribute("id").empty() &&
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
        for (const pugi::xpath_node candidate : section.select_nodes(".//*[@role='installation']"))
        {
            if (matches_revision(candidate.node(), init_system_))
                installation_sections.push_back(candidate.node());
        }
    }
    return installation_sections;
}

std::vector<BuildStep> BookLoader::collect_installation_steps(
    const pugi::xml_node &section, const pugi::xml_node &pkg_sect,
    std::vector<pugi::xml_node> installation_sections, const std::string &download_directory,
    PackageNode &node) const
{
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
    return installation_steps;
}

void BookLoader::add_init_script_steps(const pugi::xml_node &section, PackageNode &node) const
{
    static const std::regex unit_command(
        R"(^\s*(make\s+install-[A-Za-z0-9_.+-]+|systemctl\s+(--global\s+)?enable\b[^\n]*)\s*$)");
    std::vector<pugi::xml_node> scanned_parents;
    for (const pugi::xpath_node match : section.select_nodes(".//xref[@linkend] | .//ulink[@url]"))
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
            std::string command =
                trim_text(render_userinput_commands(userinput, init_system_, placeholder_values()));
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

} // namespace alfs::parser
