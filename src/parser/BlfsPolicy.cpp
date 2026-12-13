#include "alfs/parser/BlfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource BlfsPolicy::book_source() const
{
    return core::BookSource::BLFS;
}
std::string BlfsPolicy::node_prefix() const
{
    return "blfs:";
}
core::ExecContext BlfsPolicy::default_context(const std::filesystem::path &) const
{
    return core::ExecContext::ChrootRoot;
}
bool BlfsPolicy::is_buildable(const std::filesystem::path &) const
{
    return true;
}
bool BlfsPolicy::include_external_dependency_links(bool) const
{
    return false;
}
bool BlfsPolicy::uses_material_artifact_pages() const
{
    return false;
}

} // namespace alfs::parser
