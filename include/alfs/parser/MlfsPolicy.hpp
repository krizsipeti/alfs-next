#pragma once
#include "alfs/parser/BookPolicy.hpp"

namespace alfs::parser
{
class MlfsPolicy final : public BookPolicy
{
public:
    core::BookSource book_source() const override;
    std::string node_prefix() const override;
    core::ExecContext default_context(const std::filesystem::path &relative_path) const override;
    bool is_buildable(const std::filesystem::path &relative_path) const override;
    bool include_external_dependency_links(bool has_package_section) const override;
    bool uses_material_artifact_pages() const override;
    [[nodiscard]] bool strict_configuration() const override;
    [[nodiscard]] bool runner_fills_placeholder(std::string_view placeholder) const override;

    /// @brief Builds the book's "Cleaning up" pages with the base system.
    /// @param page_id `id` of the page's top-level section.
    /// @return True for `ch-tools-cleanup` (Chapter 7) and `ch-system-cleanup` (Chapter 8).
    /// @throws None.
    [[nodiscard]] bool auto_schedules_page(std::string_view page_id) const override;

    /// @brief Lists the `multilib` and `ml-<version>` branches and the multilib release tags.
    /// @param kind Branch or tag.
    /// @param name Branch or tag name.
    /// @return True for names of the multilib book.
    /// @throws None.
    [[nodiscard]] bool lists_revision_ref(RevisionRefKind kind,
                                          std::string_view name) const override;

    /// @brief Accepts the multilib release tags `ml-13.1` and `ml-r12.3`.
    /// @param name Tag name.
    /// @return True for a multilib release tag.
    /// @throws None.
    [[nodiscard]] bool is_release_tag(std::string_view name) const override;
};
} // namespace alfs::parser
