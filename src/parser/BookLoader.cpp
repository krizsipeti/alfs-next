#include "alfs/parser/BookLoader.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include "alfs/parser/KernelOptionScreen.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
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
using docbook_xml::expand_installation_xincludes;
using docbook_xml::matches_revision;
} // namespace

using namespace detail;

namespace
{
/// @brief Leaves out everything a node would build, for a page the book's policy keeps out
/// of builds.
/// @param node Node whose steps and placeholders are cleared.
/// @throws None.
void exclude_from_build(PackageNode &node)
{
    node.steps.clear();
    node.manual_placeholders.clear();
    node.user_placeholders.clear();
    node.buildable = false;
}

/// @brief Serializes a section element as a page of its own.
/// @details A `role="package"` section goes into a `sect1` with its title and its active
/// `role="installation"` siblings, so that its overview and installation are parsed
/// together. Any other section, or a package section without such siblings, stays as it is.
/// @param node Section element.
/// @param id Id of the element.
/// @param init_system Init system whose revisions are active.
/// @return The section's XML.
/// @throws None.
std::string section_page_xml(const pugi::xml_node &node, const std::string &id,
                             std::string_view init_system)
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
                std::string_view(sibling.attribute("role").as_string()) == "installation" &&
                matches_revision(sibling, init_system))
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
    return serialized.str();
}

/// @brief Appends a package's boot-script or systemd-unit subsection to the package.
/// @details Such a subsection is part of installing the package, not a separate menu
/// entry: its steps become `init:` units of the package, which also gets its placeholders,
/// and the subsection's own node keeps nothing to build.
/// @param section Node of the subsection; its steps move out.
/// @param package Node of the page's package.
/// @param init_source_page Init-script page whose tarball the steps use.
/// @throws None.
void merge_init_section(PackageNode &section, PackageNode &package,
                        const std::string &init_source_page)
{
    for (BuildStep &step : section.steps)
    {
        step.resume_unit = "init:" + init_source_page;
        package.steps.push_back(std::move(step));
    }
    for (const auto &[from, into] :
         {std::pair{&section.manual_placeholders, &package.manual_placeholders},
          std::pair{&section.user_placeholders, &package.user_placeholders}})
    {
        for (const std::string &placeholder : *from)
        {
            if (std::ranges::find(*into, placeholder) == into->end())
                into->push_back(placeholder);
        }
    }
    section.steps.clear();
    section.buildable = false;
    section.auto_schedule = false;
}

/// @brief Returns the node of an element with an id that is no section with steps: a link
/// target only.
/// @param node_id Book-prefixed id.
/// @param id Element id.
/// @param book Book of the page.
/// @return Non-buildable node named after the id.
/// @throws None.
PackageNode reference_node(const std::string &node_id, const std::string &id, BookSource book)
{
    PackageNode reference;
    reference.node_id = node_id;
    reference.xml_id = id;
    reference.name = id;
    reference.book = book;
    reference.buildable = false;
    reference.auto_schedule = false;
    return reference;
}

/// @brief Marks the init-script commands of a configuration page without sources of its own.
/// @details Configuration pages without any source of their own (e.g. BLFS' git server
/// setup) run "make install-<unit>" straight from the init-script tarball; their bare
/// `make install-*` and service commands become init steps too.
/// @param package Package whose steps are marked.
/// @param default_init_page Init-script page of the init system.
/// @throws None.
void mark_bare_init_commands(PackageNode &package, const std::string &default_init_page)
{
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
}

/// @brief Turns a package's `init:` steps into post-install steps of the init-script tarball.
/// @details Steps that start, stop, or reload a service are dropped; `make install-*`
/// commands run inside the extracted tarball, which is added to the artifacts; a step
/// that only enables units may fail; and the steps get `finish:init-N` units when the
/// package has other resume units.
/// @param package Package whose steps are changed.
/// @param init_script_tarballs Init-script tarball of each init-script page.
/// @throws None.
void finish_init_steps(PackageNode &package,
                       const std::unordered_map<std::string, SourceArtifact> &init_script_tarballs)
{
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
            if (tarball != init_script_tarballs.end() && std::regex_search(command, make_install))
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
} // namespace

/// @brief One load_book_directory() call: the book's entities, the nodes read so far, and
/// the phases that read the pages and complete the nodes.
class BookLoader::DirectoryLoad
{
public:
    /// @brief Prepares loading one book directory.
    /// @param loader Loader whose policy, init system, and overrides apply; it receives the
    ///        warnings.
    /// @param book_root Root directory of the checked-out book; must outlive the load.
    /// @throws None.
    DirectoryLoad(const BookLoader &loader, const std::filesystem::path &book_root);

    /// @brief Runs every phase.
    /// @return Parsed package and build-section nodes.
    /// @throws std::runtime_error If a required XML file cannot be opened or parsed.
    std::vector<PackageNode> run();

private:
    /// @brief A page whose elements with an id become nodes.
    struct PageSections
    {
        /// @brief Execution context of the page's steps.
        ExecContext context = ExecContext::ChrootRoot;
        /// @brief Page path below its book or overlay root, which the policy decides on.
        std::filesystem::path relative_path;
        /// @brief Chapter menu path of the page.
        std::vector<std::string> menu_path;
        /// @brief Index in the results of the page's buildable, auto-scheduled package.
        std::optional<std::size_t> package_index;
    };

    /// @brief Loads the book's entities with the overrides' and overlays' values pinned, and
    /// unpinned ones for the pages kept at the book's values.
    /// @throws std::runtime_error If an overlay entity file cannot be read.
    void load_entities();

    /// @brief Reads the book's pages and then the overlay pages.
    /// @details Overlay pages replace the book's pages of the same id and are read after the
    /// book, under the book's chapter for their directory.
    /// @param overlay_pages Pages of the overlay directories.
    /// @throws std::runtime_error If a page cannot be read.
    void read_pages(const std::vector<OverlayPage> &overlay_pages);

    /// @brief Reads one page: its package, then every element with an id.
    /// @param file Page file, its chapter menu path, and its root.
    /// @param file_entities Entities the page was expanded with.
    /// @param page_xml Entity-expanded page.
    /// @throws std::runtime_error If an included file cannot be read.
    void load_file(const OrderedBookFile &file, const EntityResolver &file_entities,
                   const std::string &page_xml);

    /// @brief Adds a node for every active element with an id that has none yet.
    /// @details A section becomes a node of its own (a package's init-script subsection is
    /// merged into the package instead); any other element a non-buildable link target.
    /// @param expanded Page with its installation includes expanded.
    /// @param page Context, path, menu path, and package of the page.
    /// @throws None.
    void add_section_nodes(const std::string &expanded, const PageSections &page);

    /// @brief Finds the tarball of each init-script page (`bootscripts`, `systemd-units`).
    /// @details GLFS/SLFS link BLFS' pages instead of carrying their own; their tarball
    /// location is built from the version entity the book does define.
    /// @return Tarball artifact by page id.
    /// @throws None.
    [[nodiscard]] std::unordered_map<std::string, SourceArtifact> find_init_script_tarballs() const;

    /// @brief Turns the init-script commands of every package into post-install steps.
    /// @throws None.
    void attach_init_script_steps();

    /// @brief Adds the dependencies of the non-buildable sections a package names to it.
    /// @throws None.
    void merge_dependency_sections();

    const BookLoader &loader_;
    const std::filesystem::path &book_root_;
    EntityResolver entities_;
    std::optional<EntityResolver> book_value_entities_;
    std::vector<PackageNode> results_;
    std::unordered_set<std::string> known_node_ids_;
};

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

BookLoader::DirectoryLoad::DirectoryLoad(const BookLoader &loader,
                                         const std::filesystem::path &book_root)
    : loader_(loader)
    , book_root_(book_root)
{
}

std::vector<PackageNode> BookLoader::DirectoryLoad::run()
{
    loader_.warnings_.clear();
    const std::vector<OverlayPage> overlay_pages =
        read_overlay_pages(loader_.overrides_.overlay_dirs);
    load_entities();
    read_pages(overlay_pages);
    attach_init_script_steps();

    if (loader_.policy_->uses_material_artifact_pages())
        merge_material_artifacts_split(results_, book_root_, entities_,
                                       book_value_entities_ ? &*book_value_entities_ : nullptr,
                                       loader_.overrides_.book_value_pages, loader_.init_system_);
    apply_artifact_overrides(results_, loader_.overrides_.artifacts,
                             loader_.overrides_.book_value_pages);
    for (PackageNode &node : results_)
        if (node.xml_id == "make-ca")
            static_cast<void>(book_artifact_helpers::stage_make_ca_certdata(node));
    merge_dependency_sections();
    resolve_kernel_option_references(results_);
    return std::move(results_);
}

void BookLoader::DirectoryLoad::load_entities()
{
    std::map<std::string, std::string> pinned = loader_.overrides_.entities;
    for (auto &[name, value] :
         overlay_entities(loader_.overrides_.overlay_dirs, book_root_, loader_.init_system_))
        pinned.insert_or_assign(name, std::move(value));

    entities_.set_init_system(loader_.init_system_);
    for (const auto &[name, value] : pinned)
        entities_.pin_entity(name, value);
    entities_.load_book_entities(book_root_);
    // Pages kept at the book's values (such as the Chapter 5 kernel headers) get
    // their own entities without the pins.
    if (!loader_.overrides_.entities.empty() && !loader_.overrides_.book_value_pages.empty())
    {
        book_value_entities_.emplace();
        book_value_entities_->set_init_system(loader_.init_system_);
        book_value_entities_->load_book_entities(book_root_);
    }
}

void BookLoader::DirectoryLoad::read_pages(const std::vector<OverlayPage> &overlay_pages)
{
    // Overlay pages replace the book's pages of the same id and are read after the
    // book, under the book's chapter for their directory.
    std::map<std::string, const OverlayPage *> overlay_by_id;
    for (const OverlayPage &page : overlay_pages)
    {
        if (!page.id.empty() && !overlay_by_id.emplace(page.id, &page).second)
            loader_.warnings_.push_back(
                "BLFS overlay page " + page.path.string() + " repeats the id '" + page.id +
                "' of " + overlay_by_id.at(page.id)->path.string() + "; it is ignored");
    }
    std::map<std::filesystem::path, std::vector<std::string>> book_menus;
    const std::filesystem::path canonical_book_root = std::filesystem::weakly_canonical(book_root_);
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
                loader_.warnings_.push_back("BLFS overlay page " + replaced->second->path.string() +
                                            " replaces the book's page '" + replaced->first + "'");
                return;
            }
        }
        load_file(file, file_entities, page_xml);
    };
    visit_book_files(book_root_, entities_, loader_.init_system_, visit_page,
                     book_value_entities_ ? &*book_value_entities_ : nullptr,
                     loader_.overrides_.book_value_pages);
    for (const OverlayPage &page : overlay_pages)
    {
        if (!page.id.empty() && overlay_by_id.at(page.id) != &page)
            continue;
        EntityResolver page_entities = entities_;
        page_entities.load_inline_doctype(page.raw_xml, page.path.parent_path());
        load_file(OrderedBookFile{.path = page.path,
                                  .menu_path = overlay_menu_path(page, book_menus),
                                  .root = page.root},
                  page_entities, page_entities.expand(page.raw_xml));
    }
}

void BookLoader::DirectoryLoad::load_file(const OrderedBookFile &file,
                                          const EntityResolver &file_entities,
                                          const std::string &page_xml)
{
    const std::filesystem::path &path = file.path;
    const std::vector<std::string> &menu_path = file.menu_path;
    const std::string expanded = expand_installation_xincludes(page_xml, path, file_entities);

    const std::filesystem::path canonical_root =
        std::filesystem::weakly_canonical(file.root.empty() ? book_root_ : file.root);
    const std::filesystem::path canonical_path = std::filesystem::weakly_canonical(path);
    const std::string relative = canonical_path.lexically_relative(canonical_root).generic_string();
    const std::filesystem::path relative_path(relative);
    const ExecContext ctx = loader_.policy_->default_context(relative_path);

    std::optional<std::size_t> file_package_index;
    if (auto pkg = loader_.parse_package_xml(expanded, ctx))
    {
        if (!menu_path.empty())
            pkg->menu_path = menu_path;
        if (!loader_.policy_->is_buildable(relative_path))
            exclude_from_build(*pkg);
        known_node_ids_.insert(pkg->node_id);
        if (pkg->buildable && pkg->auto_schedule)
            file_package_index = results_.size();
        results_.push_back(std::move(*pkg));
    }

    add_section_nodes(expanded, PageSections{.context = ctx,
                                             .relative_path = relative_path,
                                             .menu_path = menu_path,
                                             .package_index = file_package_index});
}

void BookLoader::DirectoryLoad::add_section_nodes(const std::string &expanded,
                                                  const PageSections &page)
{
    pugi::xml_document catalog_doc;
    if (!catalog_doc.load_string(expanded.c_str()))
        return;
    const std::string prefix = loader_.policy_->node_prefix();
    for (const pugi::xpath_node id_node : catalog_doc.select_nodes("//*[@id]"))
    {
        const pugi::xml_node node = id_node.node();
        if (!matches_revision(node, loader_.init_system_))
            continue;
        const std::string id = node.attribute("id").as_string();
        if (id.empty())
            continue;
        const std::string node_id = prefix + id;
        if (known_node_ids_.contains(node_id))
            continue;

        std::optional<PackageNode> section;
        if (is_section_element(node.name()))
        {
            section = loader_.parse_package_xml(section_page_xml(node, id, loader_.init_system_),
                                                page.context);
            if (section && !page.menu_path.empty())
                section->menu_path = page.menu_path;
        }

        std::string init_source_page;
        if (section && page.package_index && section->buildable && !section->steps.empty() &&
            is_section_element(node.name()) &&
            is_init_script_section(node, loader_.init_system_, init_source_page))
        {
            // A package's "Systemd Unit" / "Boot Script" subsection
            // is part of installing that package, not a separate menu
            // entry: append it to the package instead.
            merge_init_section(*section, results_[*page.package_index], init_source_page);
        }
        if (section)
        {
            if (!loader_.policy_->is_buildable(page.relative_path))
                exclude_from_build(*section);
            known_node_ids_.insert(section->node_id);
            results_.push_back(std::move(*section));
            continue;
        }

        known_node_ids_.insert(node_id);
        results_.push_back(reference_node(node_id, id, loader_.policy_->book_source()));
    }
}

std::unordered_map<std::string, SourceArtifact>
BookLoader::DirectoryLoad::find_init_script_tarballs() const
{
    std::unordered_map<std::string, SourceArtifact> init_script_tarballs;
    for (const PackageNode &candidate : results_)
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
        const std::string version = entities_.expand(reference);
        if (version == reference || version.empty())
            continue;
        SourceArtifact artifact;
        artifact.filename = stem + version + ".tar.xz";
        artifact.url = url_root + artifact.filename;
        init_script_tarballs.emplace(page, std::move(artifact));
    }
    return init_script_tarballs;
}

void BookLoader::DirectoryLoad::attach_init_script_steps()
{
    const std::unordered_map<std::string, SourceArtifact> init_script_tarballs =
        find_init_script_tarballs();
    const std::string default_init_page =
        loader_.init_system_ == "systemd" ? "systemd-units" : "bootscripts";
    for (PackageNode &package : results_)
    {
        mark_bare_init_commands(package, default_init_page);
        finish_init_steps(package, init_script_tarballs);
    }
}

void BookLoader::DirectoryLoad::merge_dependency_sections()
{
    std::unordered_map<std::string, const PackageNode *> nodes_by_id;
    for (const auto &node : results_)
        nodes_by_id.emplace(node.node_id, &node);

    const std::string book_prefix = loader_.policy_->node_prefix();
    for (auto &node : results_)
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
    return DirectoryLoad(*this, book_root).run();
}

} // namespace alfs::parser
