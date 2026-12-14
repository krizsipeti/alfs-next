#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/BookPolicy.hpp"

#include <map>
#include <memory>
#include <string>

namespace alfs::parser
{

/// @brief Creates the policy of one book, for parsing and for its revision picker.
///
/// @param book Book source.
/// @return The book's policy.
/// @throws std::invalid_argument If the book source is unknown.
[[nodiscard]] std::unique_ptr<const BookPolicy> make_book_policy(core::BookSource book);

/// @brief Creates a loader for one book.
///
/// @param book Book source.
/// @param init_system Init system used to filter revision-specific content.
/// @param paper_size Paper size used when rendering commands.
/// @param locales Glibc locales the glibc page installs.
/// @param replaceables User values of book placeholders keyed by every spelling `<name>`.
/// @return The loader.
/// @throws std::invalid_argument If the book source is unknown.
std::unique_ptr<BookLoader> make_book_loader(core::BookSource book,
                                             std::string init_system = "systemd",
                                             std::string paper_size = "A4",
                                             LocaleSelection locales = {},
                                             std::map<std::string, std::string> replaceables = {});

} // namespace alfs::parser
