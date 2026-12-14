#include "alfs/parser/LfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource LfsPolicy::book_source() const
{
    return core::BookSource::LFS;
}
std::string LfsPolicy::node_prefix() const
{
    return "lfs:";
}
core::ExecContext LfsPolicy::default_context(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/")
               ? core::ExecContext::HostCrossUser
               : core::ExecContext::ChrootRoot;
}
bool LfsPolicy::is_buildable(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/") ||
           path.starts_with("chapter07/") || path.starts_with("chapter08/") ||
           path.starts_with("chapter09/") || path.starts_with("chapter10/") ||
           path.starts_with("chapter11/");
}
bool LfsPolicy::include_external_dependency_links(bool) const
{
    return false;
}
bool LfsPolicy::uses_material_artifact_pages() const
{
    return true;
}

/// @brief Base-system package pages run their configuration sections.
///
/// @return Always true.
/// @throws None.
bool LfsPolicy::runs_package_configuration() const
{
    return true;
}

} // namespace alfs::parser
