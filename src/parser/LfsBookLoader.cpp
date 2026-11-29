#include "alfs/parser/LfsBookLoader.hpp"

namespace alfs::parser
{

LfsBookLoader::LfsBookLoader(std::string init_system)
    : LfsFamilyBookLoader(std::move(init_system))
{
    set_book_source(core::BookSource::LFS);
}

std::string LfsBookLoader::node_prefix() const { return "lfs:"; }

} // namespace alfs::parser
