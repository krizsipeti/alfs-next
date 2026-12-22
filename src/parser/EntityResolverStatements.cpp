#include "alfs/parser/EntityResolver.hpp"

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "EntityResolverDetail.hpp"

namespace fs = std::filesystem;

namespace alfs::parser
{
using namespace detail;

namespace detail
{
std::size_t find_comment_end(std::string_view source, std::size_t comment_start)
{
    const std::size_t closing = source.find("-->", comment_start + 4);
    return closing == std::string_view::npos ? std::string_view::npos : closing + 3;
}
} // namespace detail

namespace
{
/// @brief Finds an entity declaration's closing angle bracket outside quotes.
///
/// @param source Entity-file content.
/// @param declaration_start Offset of `<!ENTITY`.
/// @return Offset of the declaration's closing `>`, or npos when malformed.
/// @throws None.
std::size_t find_entity_declaration_end(std::string_view source, std::size_t declaration_start)
{
    char active_quote = '\0';
    for (std::size_t position = declaration_start + 8; position < source.size(); ++position)
    {
        const char character = source[position];
        if (active_quote != '\0')
        {
            if (character == active_quote)
            {
                active_quote = '\0';
            }
            continue;
        }
        if (source.substr(position).starts_with("<!--"))
        {
            const std::size_t comment_end = find_comment_end(source, position);
            if (comment_end == std::string_view::npos)
            {
                return std::string_view::npos;
            }
            position = comment_end - 1;
            continue;
        }
        if (character == '"' || character == '\'')
        {
            active_quote = character;
        }
        else if (character == '>')
        {
            return position;
        }
    }
    return std::string_view::npos;
}

/// @brief Finds the condition delimiter in a marked-section opening tag.
///
/// @param source Entity-file content.
/// @param condition_start Offset immediately after `<![`.
/// @return Offset of the condition's opening `[`, or npos when malformed.
/// @throws None.
std::size_t find_condition_delimiter(std::string_view source, std::size_t condition_start)
{
    char active_quote = '\0';
    for (std::size_t position = condition_start; position < source.size(); ++position)
    {
        const char character = source[position];
        if (active_quote != '\0')
        {
            if (character == active_quote)
            {
                active_quote = '\0';
            }
            continue;
        }
        if (source.substr(position).starts_with("<!--"))
        {
            const std::size_t comment_end = find_comment_end(source, position);
            if (comment_end == std::string_view::npos)
            {
                return std::string_view::npos;
            }
            position = comment_end - 1;
            continue;
        }
        if (character == '"' || character == '\'')
        {
            active_quote = character;
        }
        else if (character == '[')
        {
            return position;
        }
    }
    return std::string_view::npos;
}

/// @brief Finds the matching `]]>` for a nested conditional marked section.
///
/// @param source Entity-file content.
/// @param content_start Offset immediately after the opening `[`.
/// @return Offset of the matching `]]>`, or npos when malformed.
/// @throws None.
std::size_t find_conditional_section_end(std::string_view source, std::size_t content_start)
{
    std::size_t depth = 1;
    char active_quote = '\0';
    for (std::size_t position = content_start; position < source.size();)
    {
        if (active_quote != '\0')
        {
            if (source[position] == active_quote)
            {
                active_quote = '\0';
            }
            ++position;
            continue;
        }
        if (source.substr(position).starts_with("<!--"))
        {
            position = find_comment_end(source, position);
            if (position == std::string_view::npos)
            {
                return std::string_view::npos;
            }
            continue;
        }
        if (source.substr(position).starts_with("<!["))
        {
            ++depth;
            position += 3;
            continue;
        }
        if (source.substr(position).starts_with("]]>"))
        {
            --depth;
            if (depth == 0)
            {
                return position;
            }
            position += 3;
            continue;
        }
        if (source[position] == '"' || source[position] == '\'')
        {
            active_quote = source[position];
        }
        ++position;
    }
    return std::string_view::npos;
}

/// @brief The name part of an `<!ENTITY ...>` declaration.
struct DeclarationName
{
    /// @brief Entity name, without the `%` of a parameter entity.
    std::string_view name;
    /// @brief Whether the declaration defines a parameter entity.
    bool is_parameter = false;
    /// @brief Offset of the value or `SYSTEM` keyword after the name and its white space.
    std::size_t value_start = 0;
};

/// @brief Reads the parameter marker and the name of an entity declaration.
/// @param declaration Declaration text after `<!ENTITY`, without the closing `>`.
/// @return The name and where its value starts, or nothing when the declaration ends before
///         a value (it is skipped).
/// @throws None.
std::optional<DeclarationName> read_declaration_name(std::string_view declaration)
{
    constexpr std::string_view kWhitespace = " \t\r\n";
    std::size_t value_start = declaration.find_first_not_of(kWhitespace);
    if (value_start == std::string_view::npos)
    {
        return std::nullopt;
    }

    bool is_parameter = false;
    if (declaration[value_start] == '%')
    {
        is_parameter = true;
        value_start = declaration.find_first_not_of(kWhitespace, value_start + 1);
        if (value_start == std::string_view::npos)
        {
            return std::nullopt;
        }
    }

    const std::size_t name_end = declaration.find_first_of(kWhitespace, value_start);
    if (name_end == std::string_view::npos)
    {
        return std::nullopt;
    }
    const std::string_view name = declaration.substr(value_start, name_end - value_start);
    value_start = declaration.find_first_not_of(kWhitespace, name_end);
    if (value_start == std::string_view::npos)
    {
        return std::nullopt;
    }
    return DeclarationName{.name = name, .is_parameter = is_parameter, .value_start = value_start};
}
} // namespace

/// @brief Parses declarations, external references, and conditional sections.
///
/// @param source Entity declaration text.
/// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
/// @return Statements in document order.
/// @throws std::bad_alloc If the statement list cannot grow.
std::vector<EntityResolver::Statement> EntityResolver::Statement::parse(std::string_view source,
                                                                        const fs::path &base_dir)
{
    std::vector<Statement> statements;
    std::size_t position = 0;
    while (position < source.size())
    {
        const std::string_view rest = source.substr(position);
        if (rest.starts_with("<!--"))
        {
            position = find_comment_end(source, position);
            if (position == std::string_view::npos)
            {
                return statements;
            }
            continue;
        }

        if (rest.starts_with("<!["))
        {
            position = parse_conditional_section(source, position, base_dir, statements);
            if (position == std::string_view::npos)
            {
                return statements;
            }
            continue;
        }

        if (!rest.starts_with("<!ENTITY") ||
            (position + 8 < source.size() &&
             std::isspace(static_cast<unsigned char>(source[position + 8])) == 0))
        {
            ++position;
            continue;
        }

        const std::size_t declaration_end = find_entity_declaration_end(source, position);
        if (declaration_end == std::string_view::npos)
        {
            return statements;
        }
        const std::string_view declaration =
            source.substr(position + 8, declaration_end - position - 8);
        position = declaration_end + 1;
        parse_declaration(declaration, base_dir, statements);
    }
    return statements;
}

/// @brief Parses a conditional section `<![condition[ ... ]]>` into one statement.
///
/// @param source Entity declaration text.
/// @param position Offset of the section's `<![`.
/// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
/// @param statements Statement list that receives the section.
/// @return Offset after the section's `]]>`, or `std::string_view::npos` when the section is
///         malformed or unterminated.
/// @throws std::bad_alloc If a statement list cannot grow.
std::size_t EntityResolver::Statement::parse_conditional_section(std::string_view source,
                                                                 std::size_t position,
                                                                 const fs::path &base_dir,
                                                                 std::vector<Statement> &statements)
{
    const std::size_t condition_start = position + 3;
    const std::size_t delimiter = find_condition_delimiter(source, condition_start);
    if (delimiter == std::string_view::npos)
    {
        return std::string_view::npos;
    }
    const std::size_t section_end = find_conditional_section_end(source, delimiter + 1);
    if (section_end == std::string_view::npos)
    {
        return std::string_view::npos;
    }
    Statement section;
    section.kind = Kind::ConditionalSection;
    section.name = std::string(source.substr(condition_start, delimiter - condition_start));
    section.body = parse(source.substr(delimiter + 1, section_end - delimiter - 1), base_dir);
    statements.push_back(std::move(section));
    return section_end + 3;
}

/// @brief Adds the statement of one `<!ENTITY ...>` declaration, when it is well-formed.
///
/// @param declaration Declaration text after `<!ENTITY`, without the closing `>`.
/// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
/// @param statements Statement list that receives the statement.
/// @throws std::bad_alloc If the statement list cannot grow.
void EntityResolver::Statement::parse_declaration(std::string_view declaration,
                                                  const fs::path &base_dir,
                                                  std::vector<Statement> &statements)
{
    const std::optional<DeclarationName> declared = read_declaration_name(declaration);
    if (!declared)
    {
        return;
    }
    const auto [name, is_parameter, value_start] = *declared;

    if (declaration.substr(value_start).starts_with("SYSTEM"))
    {
        const std::size_t path_quote = declaration.find_first_of("\"'", value_start + 6);
        if (path_quote != std::string_view::npos && !base_dir.empty())
        {
            const char quote = declaration[path_quote];
            const std::size_t path_end = declaration.find(quote, path_quote + 1);
            const fs::path system_id(
                std::string(declaration.substr(path_quote + 1, path_end - path_quote - 1)));
            // A book names its entity files relative to itself; an absolute
            // SYSTEM path would read any file of the host.
            if (path_end != std::string_view::npos && !system_id.is_absolute())
            {
                Statement external;
                external.kind = Kind::ExternalFile;
                external.path = base_dir / system_id;
                statements.push_back(std::move(external));
            }
        }
        return;
    }

    const char quote = declaration[value_start];
    if (quote != '"' && quote != '\'')
    {
        return;
    }
    const std::size_t value_end = declaration.find(quote, value_start + 1);
    if (value_end == std::string_view::npos)
    {
        return;
    }
    Statement entity;
    entity.kind = Kind::Declaration;
    entity.is_parameter = is_parameter;
    entity.name = is_parameter ? "%" + std::string(name) : std::string(name);
    entity.value = std::string(declaration.substr(value_start + 1, value_end - value_start - 1));
    statements.push_back(std::move(entity));
}

} // namespace alfs::parser
