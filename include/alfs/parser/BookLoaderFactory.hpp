#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/parser/BookLoader.hpp"

#include <map>
#include <memory>
#include <string>

namespace alfs::parser
{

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
