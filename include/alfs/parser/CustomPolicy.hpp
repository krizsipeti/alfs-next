#pragma once

#include "alfs/parser/BookPolicy.hpp"

namespace alfs::parser
{
    /// @brief Policy for user-defined custom packages loaded from a TOML file.
    class CustomPolicy final : public BookPolicy
    {
    public:
        /// @brief Returns the Custom book source identifier.
        ///
        /// @return core::BookSource::Custom.
        /// @throws None.
        [[nodiscard]] core::BookSource book_source() const override;

        /// @brief Returns the node ID prefix for custom packages.
        ///
        /// @return "custom:".
        /// @throws None.
        [[nodiscard]] std::string node_prefix() const override;

        /// @brief Returns the default execution context for custom packages.
        ///
        /// @param relative_path Unused relative path.
        /// @return core::ExecContext::ChrootRoot.
        /// @throws None.
        [[nodiscard]] core::ExecContext default_context(
            const std::filesystem::path &relative_path) const override;

        /// @brief Indicates whether a custom package is buildable.
        ///
        /// @param relative_path Unused relative path.
        /// @return Always true.
        /// @throws None.
        [[nodiscard]] bool is_buildable(
            const std::filesystem::path &relative_path) const override;

        /// @brief Indicates whether external dependency links are included.
        ///
        /// @param has_package_section Unused package section flag.
        /// @return Always false.
        /// @throws None.
        [[nodiscard]] bool include_external_dependency_links(
            bool has_package_section) const override;

        /// @brief Indicates whether material artifact pages are used.
        ///
        /// @return Always false.
        /// @throws None.
        [[nodiscard]] bool uses_material_artifact_pages() const override;
    };
} // namespace alfs::parser
