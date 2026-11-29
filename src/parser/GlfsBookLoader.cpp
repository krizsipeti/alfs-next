#include "alfs/parser/GlfsBookLoader.hpp"

namespace alfs::parser
{

GlfsBookLoader::GlfsBookLoader(std::string init_system)
    : BookLoader(std::move(init_system))
{
    set_book_source(core::BookSource::GLFS);
}

std::string GlfsBookLoader::node_prefix() const { return "glfs:"; }

bool GlfsBookLoader::include_external_dependency_links(bool has_package_section) const
{
    return !has_package_section;
}

} // namespace alfs::parser
