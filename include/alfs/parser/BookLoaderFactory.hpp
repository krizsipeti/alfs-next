#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/parser/BookLoader.hpp"

#include <memory>
#include <string>

namespace alfs::parser
{

std::unique_ptr<BookLoader> make_book_loader(core::BookSource book,
                                             std::string init_system = "systemd",
                                             std::string paper_size = "A4");

} // namespace alfs::parser
