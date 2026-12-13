#include "alfs/parser/BookLoaderFactory.hpp"

#include "alfs/parser/BlfsPolicy.hpp"
#include "alfs/parser/CustomPolicy.hpp"
#include "alfs/parser/GlfsPolicy.hpp"
#include "alfs/parser/LfsPolicy.hpp"
#include "alfs/parser/MlfsPolicy.hpp"
#include "alfs/parser/SlfsPolicy.hpp"

#include <stdexcept>
#include <utility>

namespace alfs::parser
{

std::unique_ptr<BookLoader> make_book_loader(core::BookSource book, std::string init_system,
                                             std::string paper_size)
{
    switch (book)
    {
    case core::BookSource::LFS:
        return std::make_unique<BookLoader>(std::make_unique<LfsPolicy>(), std::move(init_system),
                                            std::move(paper_size));
    case core::BookSource::MLFS:
        return std::make_unique<BookLoader>(std::make_unique<MlfsPolicy>(), std::move(init_system),
                                            std::move(paper_size));
    case core::BookSource::BLFS:
        return std::make_unique<BookLoader>(std::make_unique<BlfsPolicy>(), std::move(init_system),
                                            std::move(paper_size));
    case core::BookSource::GLFS:
        return std::make_unique<BookLoader>(std::make_unique<GlfsPolicy>(), std::move(init_system),
                                            std::move(paper_size));
    case core::BookSource::SLFS:
        return std::make_unique<BookLoader>(std::make_unique<SlfsPolicy>(), std::move(init_system),
                                            std::move(paper_size));
    case core::BookSource::Custom:
        return std::make_unique<BookLoader>(std::make_unique<CustomPolicy>(),
                                            std::move(init_system), std::move(paper_size));
    }
    throw std::invalid_argument("Unknown book source");
}

} // namespace alfs::parser
