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
core::ExecContext GlfsPolicy::default_context(const std::filesystem::path & /*relative_path*/) const
{
    return core::ExecContext::ChrootRoot;
}
/// @brief Tells whether a GLFS page can produce build steps.
///
/// @details The "Introduction" part only shows conventions and examples,
/// except "The Bash Shell Startup Files" (/etc/profile and profile.d), which
/// GLFS packages rely on.
///
/// @param relative_path Page path relative to the book root.
/// @return False for introduction pages other than the shell startup files.
/// @throws None.
bool GlfsPolicy::is_buildable(const std::filesystem::path &relative_path) const
{
    const std::string path = relative_path.generic_string();
    return !path.starts_with("introduction/") || path == "introduction/preparing/bash-profile.xml";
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
