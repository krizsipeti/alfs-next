#pragma once

/// @file
/// @brief Internal declarations shared by the BookLoader*.cpp files; not installed.

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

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

/// @brief Helpers shared between the BookLoader implementation files.
namespace alfs::parser::detail
{

/// @brief One file listed in a grouped page's package list.
struct GroupedPackageEntry
{
    /// @brief Path as listed (may contain a directory, e.g. `gstreamer/x.tar.xz`).
    std::string path;
    /// @brief Path appended to the download base URL.
    std::string url_path;
    /// @brief MD5 checksum when the list provides one.
    std::string md5;
    /// @brief The list line with normalized spacing, fed to `while read` loops.
    std::string raw_line;
};

/// @brief A package list written with `cat > NAME << EOF` on a grouped page.
struct GroupedPackageList
{
    std::string name;
    std::vector<GroupedPackageEntry> entries;
};

/// @brief How a grouped page iterates over its member packages.
enum class GroupLoopKind
{
    /// @brief `for package in $(grep ... LIST)`.
    ForList,
    /// @brief `while read -r line; do ... done < LIST`.
    WhileRead,
    /// @brief `for package in word {brace,expansion} glob-*`.
    ForWords
};

/// @brief One iteration of a grouped-page loop.
struct GroupLoopItem
{
    /// @brief Resume-unit file name (list path, or the loop word).
    std::string unit;
    /// @brief Matching list path, empty when the item is not from a list.
    std::string list_path;
    std::string url_path;
    std::string md5;
    std::string raw_line;
    /// @brief Loop word for ForWords loops.
    std::string word;
};

/// @brief A detected member-package loop of a grouped page.
struct GroupLoop
{
    GroupLoopKind kind = GroupLoopKind::ForList;
    std::size_t step_index = 0;
    std::vector<GroupLoopItem> items;
};

/// @brief Associates a book XML file with its hierarchical menu location.
struct OrderedBookFile
{
    std::filesystem::path path;
    std::vector<std::string> menu_path;
    /// @brief Tree the file belongs to (an overlay directory); empty means the book.
    std::filesystem::path root;
};

/// @brief Receives one book page with its entities and entity-expanded XML.
using BookFileVisitor =
    std::function<void(const OrderedBookFile &file, const EntityResolver &file_entities,
                       const std::string &expanded_xml)>;

/// @brief One page of a `[books].blfs_overlay` directory.
struct OverlayPage
{
    std::filesystem::path path;
    /// @brief Overlay directory, canonical; paths below it mirror the book's layout.
    std::filesystem::path root;
    std::string raw_xml;
    /// @brief `id` of the page's `<sect1>`; empty when it has none.
    std::string id;
};

bool is_section_element(std::string_view name);

/// @brief Extracts dependencies from role-tagged package-overview paragraphs.
///
/// @param dependency_section Package overview section containing dependencies.
/// @param role Required, recommended, or optional dependency classification.
/// @param init_system Active DocBook revision.
/// @param include_external_links Whether URL links may resolve as dependencies.
/// @param runtime_only Return only `role="runtime"` (post-install) links;
///        otherwise those links are excluded.
/// @return Dependencies selected from active, non-admonition paragraphs.
/// @throws None.
std::vector<std::string> extract_dep_links(const pugi::xml_node &dependency_section,
                                           std::string_view role, std::string_view init_system,
                                           bool include_external_links, bool runtime_only = false);

/// @brief Collects section references from explicit dependency bridgeheads.
///
/// @param pkg_sect Package overview containing dependency headings.
/// @param init_system Active DocBook revision.
/// @return Active section identifiers, excluding references marked nodep and
///         paragraphs marked nodump.
/// @throws None.
std::vector<std::string> extract_dependency_section_links(const pugi::xml_node &pkg_sect,
                                                          std::string_view init_system);

/// @brief Extracts download artifacts while keeping each checksum with its own item.
///
/// Checksums in the URL paragraph or another paragraph of the same list item
/// take precedence; following checksum-only list items are considered only
/// until the next active download entry.
///
/// @param pkg_sect Package information section containing download lists.
/// @param init_system Init-system revision used to filter XML content.
/// @return Download artifacts with their matching checksums when available.
/// @throws std::regex_error If a checksum expression cannot be compiled.
std::vector<core::SourceArtifact> extract_artifacts(const pugi::xml_node &pkg_sect,
                                                    std::string_view init_system);

/// @brief Extracts an estimated SBU from segmented lists, tables, or prose.
///
/// Ranges use their upper bound, and "less than N SBU" uses N as a
/// conservative estimate. Admonitions and revision-inactive content are ignored.
///
/// @param package_info Package information section or containing book section.
/// @param init_system Active init-system revision.
/// @return Estimated SBU, or 0.0 if no SBU figure is present.
/// @throws None.
double extract_estimated_sbu(const pugi::xml_node &package_info, std::string_view init_system);

/// @brief Tells whether a page says building the package needs an Internet connection.
///
/// @details BLFS marks such pages with the `&build-use-internet;` note
/// ("An Internet connection is needed for building this package"); the
/// similar note for tests (`&test-use-internet;`) does not count.
///
/// @param package_info Package section of the page.
/// @param init_system Init system used to select revision-specific text.
/// @return True when one of its notes says so.
/// @throws None.
bool needs_internet_for_build(const pugi::xml_node &package_info, std::string_view init_system);

/// @brief Extracts an estimated disk-space value from DocBook package information.
///
/// Segmented lists come first, then tables, then prose. Ranges use their upper
/// bound. Admonitions and revision-inactive content are ignored; an omitted
/// estimate defaults to zero.
///
/// @param package_info Package information section or containing book section.
/// @param init_system Active init-system revision.
/// @return Estimated installed disk space in megabytes, or 0.0 if absent.
/// @throws None.
double extract_estimated_disk_mb(const pugi::xml_node &package_info, std::string_view init_system);

/// @brief Removes standalone shell wrappers from a collection of build steps.
///
/// @param steps Mutable package steps from a DocBook section.
/// @return None.
/// @throws None.
void strip_noninteractive_wrappers(std::vector<core::BuildStep> &steps);

void replace_all(std::string &text, std::string_view search, std::string_view replacement);

/// @brief Extracts every `cat > NAME << EOF` package list from a command.
///
/// @details Accepts `md5  file`, `md5 dir/ file` (Xorg Legacy), and
/// bare `path` lines; comments and non-archive lines are skipped. This runs
/// for every installation command, so a command without a `<<` (which every
/// list needs) returns before the regular expressions run.
///
/// @param command Shell command text with entities expanded.
/// @return Lists with at least one archive entry.
/// @throws None.
std::vector<GroupedPackageList> parse_package_lists(const std::string &command);

/// @brief Finds the download base URL used by a grouped page's wget call.
/// @param commands Download-section commands.
/// @return `-B URL` or `url=URL` value with a trailing slash, or empty.
/// @throws None.
std::string find_download_base_url(const std::string &commands);

/// @brief Detects a member-package loop in one installation command.
///
/// @param command Installation command block.
/// @param lists Package lists created on the same page.
/// @param artifacts Source artifacts already known for the page.
/// @return The loop with one item per member, or no value.
/// @throws None.
std::optional<GroupLoop> detect_group_loop(const std::string &command,
                                           const std::vector<GroupedPackageList> &lists,
                                           const std::vector<core::SourceArtifact> &artifacts);

/// @brief Rewrites a group loop so it processes exactly one member.
/// @param command Original loop command.
/// @param loop Detected loop.
/// @param item Member to keep.
/// @return Command iterating over that member only.
/// @throws None.
std::string render_group_loop_item(const std::string &command, const GroupLoop &loop,
                                   const GroupLoopItem &item);

/// @brief Tells whether an XML id names the shared init-script package page.
/// @param xml_id Section id.
/// @return True for `systemd-units` and `bootscripts`.
/// @throws None.
bool is_init_script_package_id(std::string_view xml_id);

/// @brief Returns the shared init-script page a link points to.
/// @param link `xref` (linkend) or `ulink` (e.g. GLFS linking BLFS'
///        `.../introduction/bootscripts.html`).
/// @return `systemd-units`, `bootscripts`, or empty.
/// @throws None.
std::string init_script_page_of(const pugi::xml_node &link);

/// @brief Classifies a package subsection that installs its boot script
///        or systemd unit ("Boot Script" / "Systemd Unit").
///
/// @param section Subsection element (sect2/sect3) with an id.
/// @param init_system Active revision.
/// @param[out] source_page `systemd-units` or `bootscripts` when the
///        subsection installs from that shared tarball, else empty.
/// @return True when the subsection belongs at the end of its package.
/// @throws None.
bool is_init_script_section(const pugi::xml_node &section, std::string_view init_system,
                            std::string &source_page);

/// @brief Wraps a `make install-<name>` command so it runs inside a
///        temporary extraction of the shared init-script tarball.
/// @param command Book command, e.g. `make install-httpd`.
/// @param tarball Tarball file name inside /sources.
/// @return Self-contained shell command that cleans up after itself.
/// @throws None.
std::string wrap_init_script_command(const std::string &command, const std::string &tarball);

/// @brief Attaches book-wide materials, reading them with the book's own entities
///        for the pages that keep book values.
///
/// @param nodes Loaded nodes; pages named by @p book_value_pages are merged apart.
/// @param book_root Root directory of the book.
/// @param entities Entities with the overrides pinned.
/// @param book_value_entities Entities without overrides, or nullptr when none.
/// @param book_value_pages Page ids that keep the book's own values.
/// @param init_system Init system used for conditional text.
/// @throws std::runtime_error When a material page cannot be read.
void merge_material_artifacts_split(std::vector<core::PackageNode> &nodes,
                                    const std::filesystem::path &book_root,
                                    const EntityResolver &entities,
                                    const EntityResolver *book_value_entities,
                                    const std::vector<std::string> &book_value_pages,
                                    const std::string &init_system);

/// @brief Gives archives named by an override their URL and checksum.
///
/// @param nodes Loaded nodes.
/// @param replacements Archives from core::BookOverrides::artifacts, matched by filename.
/// @param book_value_pages Page ids that keep the book's own archives.
/// @throws None.
void apply_artifact_overrides(std::vector<core::PackageNode> &nodes,
                              const std::vector<core::SourceArtifact> &replacements,
                              const std::vector<std::string> &book_value_pages);

/// @brief Visits the book's XML files in book order, reading and expanding each once.
///
/// @details Files reachable from `index.xml` are visited in XInclude
/// order (pre-order, before their own includes) with their menu
/// hierarchy; without `index.xml` every XML file is visited in path
/// order. Each file is read and entity-expanded once and handed to
/// @p visitor, so callers do not parse the book a second time.
///
/// @param book_root Root directory of the checked-out book.
/// @param book_entities Entity definitions loaded from the book.
/// @param init_system Init system used to select revision-specific titles.
/// @param visitor Called once per file, in book order.
/// @param book_value_entities Optional entities without overrides, used for
///        the files that declare one of @p book_value_pages as an `id`.
/// @param book_value_pages Page ids that keep the book's own entity values.
/// @throws std::runtime_error If a traversed XML file cannot be opened.
void visit_book_files(const std::filesystem::path &book_root, const EntityResolver &book_entities,
                      std::string_view init_system, const BookFileVisitor &visitor,
                      const EntityResolver *book_value_entities = nullptr,
                      const std::vector<std::string> &book_value_pages = {});

/// @brief Collects the entity values that overlay `.ent` files set.
///
/// @details Values are expanded against the book's entities, so an overlay may
/// refer to book entities such as `&gnome-download-http;`; a later overlay wins.
///
/// @param overlay_dirs Overlay directories.
/// @param book_root Book checkout.
/// @param init_system Init system for conditional entity sections.
/// @return Entity name to expanded value.
/// @throws std::runtime_error If an entity file cannot be read.
std::map<std::string, std::string>
overlay_entities(const std::vector<std::filesystem::path> &overlay_dirs,
                 const std::filesystem::path &book_root, std::string_view init_system);

/// @brief Returns the `id` of the first `<sect1>` of a page.
///
/// @param xml Page text.
/// @return The id, or an empty string for pages without one.
/// @throws None.
std::string page_section_id(std::string_view xml);

/// @brief Reads every page of the overlay directories.
///
/// @param overlay_dirs Overlay directories, in configuration order.
/// @return Pages sorted by path within each directory.
/// @throws std::runtime_error If an overlay directory does not exist or a page cannot be read.
std::vector<OverlayPage> read_overlay_pages(const std::vector<std::filesystem::path> &overlay_dirs);

/// @brief Chooses the menu path of an overlay page.
///
/// @param page Overlay page.
/// @param book_menus Menu path of the book's pages per directory relative to the book.
/// @return The book's chapter for the page's directory, else the directory names.
/// @throws None.
std::vector<std::string>
overlay_menu_path(const OverlayPage &page,
                  const std::map<std::filesystem::path, std::vector<std::string>> &book_menus);

/// @brief Renders a `<screen><userinput>` node, converting `<prompt>` sequences into heredocs.
///
/// @param ui_node The `<userinput>` XML node.
/// @param init_system Active init system filter.
/// @param values Configured paper size, locale, and user placeholder values.
/// @return Rendered shell command block; empty when prompts have no command before them.
/// @throws None.
std::string render_userinput_commands(const pugi::xml_node &ui_node, const std::string &init_system,
                                      const command_markup::PlaceholderValues &values);

} // namespace alfs::parser::detail
