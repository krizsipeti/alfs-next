#include "alfs/parser/BlfsBookLoader.hpp"

namespace alfs::parser
{

BlfsBookLoader::BlfsBookLoader(std::string init_system)
    : BookLoader(std::move(init_system))
{
    set_book_source(core::BookSource::BLFS);
}

std::string BlfsBookLoader::node_prefix() const { return "blfs:"; }

} // namespace alfs::parser
