#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookPolicy.hpp"

#include <filesystem>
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
    BookLoader(std::unique_ptr<const BookPolicy> policy, std::string init_system = "systemd",
               std::string paper_size = "A4", LocaleSelection locales = {});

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
    /// @param book_root Root directory of the base book checkout.
    /// @param init_system Init system used to filter book revisions.
    /// @param plan Plan receiving the extracted setup commands and environment.
    /// @throws std::runtime_error If required setup content cannot be read.
    static void extract_bootstrap_setup(const std::filesystem::path &book_root,
                                        std::string_view init_system, core::BuildPlan &plan);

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

    std::optional<core::PackageNode>
    parse_package_xml_impl(const std::string &resolved_xml_content,
                           core::ExecContext default_context) const;
};

} // namespace alfs::parser
