#include "alfs/parser/CustomPolicy.hpp"

namespace alfs::parser
{
    core::BookSource CustomPolicy::book_source() const
    {
        return core::BookSource::Custom;
    }

    std::string CustomPolicy::node_prefix() const
    {
        return "custom:";
    }

    core::ExecContext CustomPolicy::default_context(
        const std::filesystem::path &) const
    {
        return core::ExecContext::ChrootRoot;
    }

    bool CustomPolicy::is_buildable(const std::filesystem::path &) const
    {
        return true;
    }

    bool CustomPolicy::include_external_dependency_links(bool) const
    {
        return false;
    }

    bool CustomPolicy::uses_material_artifact_pages() const
    {
        return false;
    }
} // namespace alfs::parser
