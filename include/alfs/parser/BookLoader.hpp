#pragma once

#include "alfs/core/BookOverrides.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookPolicy.hpp"
#include "alfs/parser/CommandMarkup.hpp"

#include <pugixml.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser
{

/// @brief Which glibc locales the glibc page installs.
struct LocaleSelection
{
    /// @brief "full" (`make localedata/install-locales`) or "minimal" (the book's
    ///        `localedef` list plus @ref locale).
    std::string set = "full";
    /// @brief Target locale added to a minimal set, such as `hu_HU.UTF-8`.
    std::string locale;
};

/// @brief Parses package recipes and ordered content from a single book.
class BookLoader
{
public:
    /// @brief Creates a loader configured for one book policy and command generation settings.
    ///
    /// @param policy Book-specific parsing policy.
    /// @param init_system Init system used to filter revision-specific content.
    /// @param paper_size Paper size used when rendering applicable commands.
    /// @param locales Glibc locales the glibc page installs.
    /// @param replaceables User values of book placeholders keyed by every spelling
    ///        written as `<name>` (see core::PlaceholderRules::values_for()).
    BookLoader(std::unique_ptr<const BookPolicy> policy, std::string init_system = "systemd",
               std::string paper_size = "A4", LocaleSelection locales = {},
               std::map<std::string, std::string> replaceables = {});

    /// @brief Parses one resolved package XML document.
    ///
    /// @param resolved_xml_content XML content after entity and include resolution.
    /// @param default_context Execution context used when the document does not specify one.
    /// @return Parsed package node, or no value when the document is not a package.
    std::optional<core::PackageNode>
    parse_package_xml(const std::string &resolved_xml_content,
                      core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

    /// @brief Loads XML files from a book directory in book-defined order.
    ///
    /// @param book_root Root directory of the checked-out book.
    /// @return Parsed package and build-section nodes.
    /// @throws std::runtime_error If a required XML file cannot be opened or parsed.
    std::vector<core::PackageNode>
    load_book_directory(const std::filesystem::path &book_root) const;

    /// @brief Extracts Chapter 4 and Chapter 7 setup commands into a build plan.
    ///
    /// @details The Chapter 4 commands run on the build host: for a 32-bit
    /// `plan.target_arch` their `$(uname -m)` becomes it.
    ///
    /// @param book_root Root directory of the base book checkout.
    /// @param init_system Init system used to filter book revisions.
    /// @param plan Plan receiving the extracted setup commands and environment; its
    ///        `target_arch` is set.
    /// @throws std::runtime_error If required setup content cannot be read.
    static void extract_bootstrap_setup(const std::filesystem::path &book_root,
                                        std::string_view init_system, core::BuildPlan &plan);

    /// @brief Sets the entity and artifact overrides applied by load_book_directory().
    ///
    /// @param overrides Entities pinned before the book's entity files are read,
    ///        pages that keep the book's values, and replacement archives.
    /// @throws None.
    void set_overrides(core::BookOverrides overrides);

    /// @brief Returns what the last load_book_directory() call warned about.
    ///
    /// @return Messages such as overlay pages that replace book pages.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &warnings() const;

    /// @brief Returns the immutable book policy used by this loader.
    ///
    /// @return The loader's active book policy.
    const BookPolicy &policy() const;

    /// @brief Returns the init system used to filter revision-specific XML.
    ///
    /// @return The configured init-system name.
    const std::string &init_system() const;

    /// @brief Loads custom package recipes from a TOML file into BookSource::Custom PackageNodes.
    ///
    /// @details The recipes are read with core::read_custom_recipes(). A tracked recipe
    /// (with `[package.source]`) gets its version and its source file, ahead of the
    /// recipe's own artifacts, from the release that `custom-update` recorded in the lock
    /// file beside @p toml_path (core::custom_lock_path()); `plan` never looks upstream.
    ///
    /// @param toml_path Path to the custom packages TOML file; returns empty vector if path is
    /// empty.
    /// @param unlocked Null to refuse a tracked recipe without a usable release (for `plan`,
    ///        which builds what it loads); otherwise receives one message per such recipe
    ///        (and for an unreadable lock), whose node is loaded without the release: its
    ///        pinned version or none, and only the recipe's own artifacts (for the menu).
    /// @return Vector of parsed custom PackageNode definitions.
    /// @throws std::runtime_error If the file does not exist when specified, cannot be parsed, or
    /// has invalid fields, or, with @p unlocked null, the lock is invalid or has no release for
    /// a tracked recipe or one resolved for other source settings.
    [[nodiscard]] static std::vector<core::PackageNode>
    load_custom_packages(const std::filesystem::path &toml_path,
                         std::vector<std::string> *unlocked = nullptr);

private:
    std::unique_ptr<const BookPolicy> policy_;
    std::string init_system_;
    std::string paper_size_;
    LocaleSelection locales_;
    std::map<std::string, std::string> replaceables_;
    core::BookOverrides overrides_;
    /// @brief Warnings of the last load; load_book_directory() is logically const.
    mutable std::vector<std::string> warnings_;

    std::optional<core::PackageNode>
    parse_package_xml_impl(const std::string &resolved_xml_content,
                           core::ExecContext default_context) const;

    /// @brief One load_book_directory() call (defined in BookLoader.cpp).
    class DirectoryLoad;

    /// @brief Reads what a page's package overview says: size estimates, the build network
    /// note, kernel options, dependency links, and source artifacts.
    /// @param section Page section.
    /// @param pkg_sect Package overview section (`role="package"`), or an empty node.
    /// @param base_page_without_package True for a page the base system runs without a
    ///        package; the sizes in its text describe the whole system and are not read.
    /// @param node Package being parsed.
    /// @throws None.
    void read_package_overview(const pugi::xml_node &section, const pugi::xml_node &pkg_sect,
                               bool base_page_without_package, core::PackageNode &node) const;

    /// @brief Finds a page's "Downloading ..." section, whose commands become download steps.
    /// @param section Page section.
    /// @return The first such subsection, or an empty node.
    /// @throws None.
    [[nodiscard]] pugi::xml_node find_download_section(const pugi::xml_node &section) const;

    /// @brief Finds the sections whose commands build and install a page's package.
    /// @details The page itself when it is an installation section; on a `sect1` page what
    /// sect1_installation_sections() finds; on other pages every active `role="installation"`
    /// element. Without any, the first active untyped subsection titled "Installation..." or
    /// "Installing...".
    /// @param section Page section.
    /// @param pkg_sect Package overview section, or an empty node.
    /// @param download_sect Download section, which is never an installation section.
    /// @return The sections in book order; empty when the page has none.
    /// @throws None.
    [[nodiscard]] std::vector<pugi::xml_node>
    find_installation_sections(const pugi::xml_node &section, const pugi::xml_node &pkg_sect,
                               const pugi::xml_node &download_sect) const;

    /// @brief Finds the installation sections among the subsections of a `sect1` page.
    /// @param section `sect1` page section.
    /// @param pkg_sect Package overview section, or an empty node.
    /// @param download_sect Download section, which is skipped.
    /// @return Installation, Qt prefix, and (on package pages) configuration sections and
    ///         untyped sections with active commands, in book order; without any, every active
    ///         `role="installation"` element.
    /// @throws None.
    [[nodiscard]] std::vector<pugi::xml_node>
    sect1_installation_sections(const pugi::xml_node &section, const pugi::xml_node &pkg_sect,
                                const pugi::xml_node &download_sect) const;

    /// @brief Collects the steps of a page's installation sections.
    /// @param section Page section; a page without package overview and installation
    ///        sections has its commands collected from it.
    /// @param pkg_sect Package overview section, or an empty node.
    /// @param installation_sections Sections find_installation_sections() found.
    /// @param download_directory Directory the download commands create, which every
    ///        installation command enters first; empty for none.
    /// @param node Package being parsed; receives placeholders that need the user.
    /// @return Steps in document order, without non-interactive shell wrappers.
    /// @throws std::runtime_error If a command contains an unexpanded entity.
    [[nodiscard]] std::vector<core::BuildStep>
    collect_installation_steps(const pugi::xml_node &section, const pugi::xml_node &pkg_sect,
                               std::vector<pugi::xml_node> installation_sections,
                               const std::string &download_directory,
                               core::PackageNode &node) const;

    /// @brief Adds the boot-script and systemd-unit commands of a package's configuration text.
    /// @details Boot scripts / systemd units installed from the shared BLFS tarball inside the
    /// package's configuration text (no own subsection id), e.g. `make install-kea-dhcpd` next
    /// to a link to the units page, become `init:` post-install steps, replacing an identical
    /// earlier step. Subsections with an id are merged by load_book_directory().
    /// @param section Page section.
    /// @param node Package being parsed, whose steps are collected.
    /// @throws None.
    void add_init_script_steps(const pugi::xml_node &section, core::PackageNode &node) const;

    /// @brief Collects the build steps of one installation, prefix, or configuration section.
    /// @param scope Section whose `<screen><userinput>` commands are read.
    /// @param command_prefix Text put before every command (such as a `cd`).
    /// @param node Package being parsed; receives placeholders that need the user.
    /// @return Steps in document order.
    /// @throws std::runtime_error If a command contains an unexpanded entity.
    [[nodiscard]] std::vector<core::BuildStep>
    collect_section_steps(const pugi::xml_node &scope, const std::string &command_prefix,
                          core::PackageNode &node) const;

    /// @brief Tells whether a command is left out before it is rendered.
    /// @param userinput `<userinput>` element of the command.
    /// @param scope Section the commands are collected from.
    /// @param configuration True when `scope` is a configuration section.
    /// @param node Package being parsed.
    /// @return True for inactive, reader-only, documentation, example, or unwanted locale commands.
    /// @throws None.
    [[nodiscard]] bool skips_command(const pugi::xml_node &userinput, const pugi::xml_node &scope,
                                     bool configuration, const core::PackageNode &node) const;

    /// @brief Renders one command into a build step without the section prefix.
    /// @param userinput `<userinput>` element of the command.
    /// @param configuration True for a configuration-section command.
    /// @param node Package being parsed (for error messages).
    /// @return Step with one command, possibly empty.
    /// @throws std::runtime_error If the command contains an unexpanded entity.
    [[nodiscard]] core::BuildStep render_step(const pugi::xml_node &userinput, bool configuration,
                                              const core::PackageNode &node) const;

    /// @brief Tells whether a command lies in a subsection the policy marks as an example.
    /// @param userinput `<userinput>` element of the command.
    /// @param scope Section the commands are collected from.
    /// @return True when a section between the command and `scope` (inclusive) is an example.
    /// @throws None.
    [[nodiscard]] bool is_in_configuration_example(const pugi::xml_node &userinput,
                                                   const pugi::xml_node &scope) const;

    /// @brief Returns the values the loader substitutes for book placeholders.
    /// @return Paper size, locale, and the user values of the loader.
    /// @throws None.
    [[nodiscard]] command_markup::PlaceholderValues placeholder_values() const;

    /// @brief Records the placeholders of a command that ask the user for a value.
    /// @param userinput `<userinput>` element of the command.
    /// @param configuration True for a configuration-section command.
    /// @param node Package being parsed; receives every such placeholder in
    ///        `user_placeholders` and those without a value in `manual_placeholders`.
    /// @return True when a placeholder has no value and the command must be left out.
    /// @throws None.
    [[nodiscard]] bool records_placeholders(const pugi::xml_node &userinput, bool configuration,
                                            core::PackageNode &node) const;
};

} // namespace alfs::parser
