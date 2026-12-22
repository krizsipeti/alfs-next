#pragma once

/// @file
/// @brief Internal declarations shared by the EntityResolver*.cpp files; not installed.

#include "alfs/parser/EntityResolver.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser
{

/// @brief One statement of an entity declaration text, parsed once and replayed.
struct EntityResolver::Statement
{
    /// @brief Statement categories found in entity files and DOCTYPE subsets.
    enum class Kind
    {
        Declaration,
        ExternalFile,
        ConditionalSection
    };

    /// @brief Category of this statement.
    Kind kind = Kind::Declaration;

    /// @brief Entity name (`%`-prefixed for parameter entities), or the raw
    /// condition text of a conditional section.
    std::string name;

    /// @brief Replacement text of a declaration.
    std::string value;

    /// @brief Whether a declaration defines a parameter entity.
    bool is_parameter = false;

    /// @brief Resolved path of an external entity file.
    std::filesystem::path path;

    /// @brief Statements inside a conditional section.
    std::vector<Statement> body;

    /// @brief Parses declarations, external references, and conditional sections.
    ///
    /// @details Parsing depends only on the text, so the result can be
    /// cached per file and replayed against any entity state. Malformed or
    /// unterminated constructs end the statement list, as the books'
    /// own entity files are trusted input.
    ///
    /// @param source Entity declaration text.
    /// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
    /// @return Statements in document order.
    /// @throws std::bad_alloc If the statement list cannot grow.
    static std::vector<Statement> parse(std::string_view source,
                                        const std::filesystem::path &base_dir);
};

namespace detail
{
/// @brief Finds the position immediately after an XML comment.
///
/// @param source Source text containing the comment.
/// @param comment_start Offset of the opening `<!--` delimiter.
/// @return Offset after `-->`, or `std::string_view::npos` if unclosed.
/// @throws None.
std::size_t find_comment_end(std::string_view source, std::size_t comment_start);
} // namespace detail

} // namespace alfs::parser
