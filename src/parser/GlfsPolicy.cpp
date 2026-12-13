#include "alfs/parser/GlfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource GlfsPolicy::book_source() const
{
    return core::BookSource::GLFS;
}
std::string GlfsPolicy::node_prefix() const
{
    return "glfs:";
}
core::ExecContext GlfsPolicy::default_context(const std::filesystem::path &) const
{
    return core::ExecContext::ChrootRoot;
}
bool GlfsPolicy::is_buildable(const std::filesystem::path &) const
{
    return true;
}
bool GlfsPolicy::include_external_dependency_links(bool has_package_section) const
{
    return !has_package_section;
}
bool GlfsPolicy::uses_material_artifact_pages() const
{
    return false;
}

} // namespace alfs::parser
