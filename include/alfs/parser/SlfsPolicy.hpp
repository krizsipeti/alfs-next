#pragma once
#include "alfs/parser/BookPolicy.hpp"

namespace alfs::parser
{
class SlfsPolicy final : public BookPolicy
{
public:
    core::BookSource book_source() const override;
    std::string node_prefix() const override;
    core::ExecContext default_context(const std::filesystem::path &relative_path) const override;
    bool is_buildable(const std::filesystem::path &relative_path) const override;
    bool include_external_dependency_links(bool has_package_section) const override;
    bool uses_material_artifact_pages() const override;
    [[nodiscard]] std::string_view canonical_section_role(std::string_view role) const override;
    [[nodiscard]] bool skips_configuration_example(std::string_view section_id) const override;
};
} // namespace alfs::parser
