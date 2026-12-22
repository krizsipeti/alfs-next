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

private:
    /// @brief Parses a conditional section `<![condition[ ... ]]>` into one statement.
    ///
    /// @param source Entity declaration text.
    /// @param position Offset of the section's `<![`.
    /// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
    /// @param statements Statement list that receives the section.
    /// @return Offset after the section's `]]>`, or `std::string_view::npos` when the section
    ///         is malformed or unterminated, which ends the statement list.
    /// @throws std::bad_alloc If a statement list cannot grow.
    static std::size_t parse_conditional_section(std::string_view source, std::size_t position,
                                                 const std::filesystem::path &base_dir,
                                                 std::vector<Statement> &statements);

    /// @brief Adds the statement of one `<!ENTITY ...>` declaration, when it is well-formed.
    ///
    /// @details A `SYSTEM` declaration becomes an external file reference
    /// (when @p base_dir allows one), a quoted value an entity declaration;
    /// anything else is skipped.
    ///
    /// @param declaration Declaration text after `<!ENTITY`, without the closing `>`.
    /// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
    /// @param statements Statement list that receives the statement.
    /// @throws std::bad_alloc If the statement list cannot grow.
    static void parse_declaration(std::string_view declaration,
                                  const std::filesystem::path &base_dir,
                                  std::vector<Statement> &statements);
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
