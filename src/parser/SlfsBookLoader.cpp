#include "alfs/parser/SlfsBookLoader.hpp"

namespace alfs::parser
{

SlfsBookLoader::SlfsBookLoader(std::string init_system)
    : BookLoader(std::move(init_system))
{
    set_book_source(core::BookSource::SLFS);
}

std::string SlfsBookLoader::node_prefix() const { return "slfs:"; }

bool SlfsBookLoader::include_external_dependency_links(bool) const
{
    return true;
}

} // namespace alfs::parser
