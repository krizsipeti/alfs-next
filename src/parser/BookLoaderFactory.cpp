#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/BlfsBookLoader.hpp"
#include "alfs/parser/GlfsBookLoader.hpp"
#include "alfs/parser/LfsBookLoader.hpp"
#include "alfs/parser/MlfsBookLoader.hpp"
#include "alfs/parser/SlfsBookLoader.hpp"
#include <stdexcept>
#include <utility>

namespace alfs::parser
{

std::unique_ptr<BookLoader> make_book_loader(
    core::BookSource book,
    std::string init_system)
{
    switch (book)
    {
    case core::BookSource::LFS:
        return std::make_unique<LfsBookLoader>(std::move(init_system));
    case core::BookSource::MLFS:
        return std::make_unique<MlfsBookLoader>(std::move(init_system));
    case core::BookSource::BLFS:
        return std::make_unique<BlfsBookLoader>(std::move(init_system));
    case core::BookSource::GLFS:
        return std::make_unique<GlfsBookLoader>(std::move(init_system));
    case core::BookSource::SLFS:
        return std::make_unique<SlfsBookLoader>(std::move(init_system));
    case core::BookSource::Custom:
        throw std::invalid_argument("Custom books require an explicit BookLoader configuration");
    }
    throw std::invalid_argument("Unknown book source");
}

} // namespace alfs::parser
