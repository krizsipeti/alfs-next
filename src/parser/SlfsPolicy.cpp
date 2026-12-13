#include "alfs/parser/SlfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource SlfsPolicy::book_source() const
{
    return core::BookSource::SLFS;
}
std::string SlfsPolicy::node_prefix() const
{
    return "slfs:";
}
core::ExecContext SlfsPolicy::default_context(const std::filesystem::path &) const
{
    return core::ExecContext::ChrootRoot;
}
bool SlfsPolicy::is_buildable(const std::filesystem::path &) const
{
    return true;
}
bool SlfsPolicy::include_external_dependency_links(bool) const
{
    return true;
}
bool SlfsPolicy::uses_material_artifact_pages() const
{
    return false;
}

} // namespace alfs::parser
