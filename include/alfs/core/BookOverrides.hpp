#pragma once

#include "alfs/core/SourceArtifact.hpp"

#include <map>
#include <string>
#include <vector>

namespace alfs::core
{

/// @brief Changes applied to a book while it is loaded, before its pages are expanded.
/// @details The general form of a version override: entity values that win over
/// the book's own declarations (so every page that references them follows),
/// pages that keep the book's values, and the checksums of the source archives
/// the new values name. The kernel version override is the first user.
struct BookOverrides
{
    /// @brief Entity name (without `&`/`;`) to the value that replaces the book's.
    std::map<std::string, std::string> entities;
    /// @brief `id` of pages expanded with the book's own entity values.
    std::vector<std::string> book_value_pages;
    /// @brief Archives whose URL and checksum replace those of artifacts with the same filename.
    std::vector<SourceArtifact> artifacts;

    /// @brief Tells whether nothing is overridden.
    /// @return True without entities and artifacts.
    /// @throws None.
    [[nodiscard]] bool empty() const { return entities.empty() && artifacts.empty(); }
};

} // namespace alfs::core
