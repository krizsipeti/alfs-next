#include "alfs/parser/MlfsBookLoader.hpp"

namespace alfs::parser
{

MlfsBookLoader::MlfsBookLoader(std::string init_system)
    : LfsFamilyBookLoader(std::move(init_system))
{
    set_book_source(core::BookSource::MLFS);
}

std::string MlfsBookLoader::node_prefix() const { return "mlfs:"; }

} // namespace alfs::parser
