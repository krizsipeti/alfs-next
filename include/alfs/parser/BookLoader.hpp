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
    /// @param toml_path Path to the custom packages TOML file; returns empty vector if path is
    /// empty.
    /// @return Vector of parsed custom PackageNode definitions.
    /// @throws std::runtime_error If the file does not exist when specified, cannot be parsed, or
    /// has invalid fields.
    [[nodiscard]] static std::vector<core::PackageNode>
    load_custom_packages(const std::filesystem::path &toml_path);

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
