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

namespace
{
/// @brief Creates the parsing policy of a book.
/// @param book Book source.
/// @return The book's policy.
/// @throws std::invalid_argument If the book source is unknown.
std::unique_ptr<const BookPolicy> make_policy(core::BookSource book)
{
    switch (book)
    {
    case core::BookSource::LFS:
        return std::make_unique<LfsPolicy>();
    case core::BookSource::MLFS:
        return std::make_unique<MlfsPolicy>();
    case core::BookSource::BLFS:
        return std::make_unique<BlfsPolicy>();
    case core::BookSource::GLFS:
        return std::make_unique<GlfsPolicy>();
    case core::BookSource::SLFS:
        return std::make_unique<SlfsPolicy>();
    case core::BookSource::Custom:
        return std::make_unique<CustomPolicy>();
    }
    throw std::invalid_argument("Unknown book source");
}
} // namespace

/// @brief Creates a loader for one book.
/// @param book Book source.
/// @param init_system Init system used to filter revision-specific content.
/// @param paper_size Paper size used when rendering commands.
/// @param locales Glibc locales the glibc page installs.
/// @param replaceables User values of book placeholders keyed by every spelling `<name>`.
/// @return The loader.
/// @throws std::invalid_argument If the book source is unknown.
std::unique_ptr<BookLoader> make_book_loader(core::BookSource book, std::string init_system,
                                             std::string paper_size, LocaleSelection locales,
                                             std::map<std::string, std::string> replaceables)
{
    return std::make_unique<BookLoader>(make_policy(book), std::move(init_system),
                                        std::move(paper_size), std::move(locales),
                                        std::move(replaceables));
}

} // namespace alfs::parser
