#include "alfs/parser/EntityResolver.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace alfs::parser
{
    namespace
    {
        /// @brief Trims ASCII whitespace from both ends of a string.
        ///
        /// @param value Text to normalize.
        /// @return The trimmed text.
        /// @throws None.
        std::string trim_ascii(std::string value)
        {
            const std::size_t first = value.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return {};
            }
            const std::size_t last = value.find_last_not_of(" \t\r\n");
            return value.substr(first, last - first + 1);
        }

        /// @brief Converts ASCII letters in a string to uppercase.
        ///
        /// @param value Text to normalize.
        /// @return Uppercase text.
        /// @throws None.
        std::string uppercase_ascii(std::string value)
        {
            std::transform(
                value.begin(), value.end(), value.begin(),
                [](unsigned char character)
                {
                    return static_cast<char>(std::toupper(character));
                });
            return value;
        }

        /// @brief Finds the position immediately after an XML comment.
        ///
        /// @param source Source text containing the comment.
        /// @param comment_start Offset of the opening `<!--` delimiter.
        /// @return Offset after `-->`, or `std::string_view::npos` if unclosed.
        /// @throws None.
        std::size_t find_comment_end(
            std::string_view source,
            std::size_t comment_start)
        {
            const std::size_t closing = source.find("-->", comment_start + 4);
            return closing == std::string_view::npos
                       ? std::string_view::npos
                       : closing + 3;
        }

        /// @brief Finds an entity declaration's closing angle bracket outside quotes.
        ///
        /// @param source Entity-file content.
        /// @param declaration_start Offset of `<!ENTITY`.
        /// @return Offset of the declaration's closing `>`, or npos when malformed.
        /// @throws None.
        std::size_t find_entity_declaration_end(
            std::string_view source,
            std::size_t declaration_start)
        {
            char active_quote = '\0';
            for (std::size_t position = declaration_start + 8;
                 position < source.size();
                 ++position)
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
                    const std::size_t comment_end =
                        find_comment_end(source, position);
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
        std::size_t find_condition_delimiter(
            std::string_view source,
            std::size_t condition_start)
        {
            char active_quote = '\0';
            for (std::size_t position = condition_start;
                 position < source.size();
                 ++position)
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
                    const std::size_t comment_end =
                        find_comment_end(source, position);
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
        std::size_t find_conditional_section_end(
            std::string_view source,
            std::size_t content_start)
        {
            std::size_t depth = 1;
            char active_quote = '\0';
            for (std::size_t position = content_start;
                 position < source.size();)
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

        /// @brief Finds the opening bracket of a DOCTYPE internal subset.
        ///
        /// @param source XML document text.
        /// @param doctype_start Offset of `<!DOCTYPE`.
        /// @return Offset of the subset's opening `[`, or npos when absent.
        /// @throws None.
        std::size_t find_internal_subset_start(
            std::string_view source,
            std::size_t doctype_start)
        {
            char active_quote = '\0';
            for (std::size_t position = doctype_start + 9;
                 position < source.size();
                 ++position)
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
                    const std::size_t comment_end =
                        find_comment_end(source, position);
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
                else if (character == '>')
                {
                    return std::string_view::npos;
                }
            }
            return std::string_view::npos;
        }

        /// @brief Finds the closing bracket of a DOCTYPE subset outside nested sections.
        ///
        /// @param source XML document text.
        /// @param subset_content_start Offset after the subset's opening `[`.
        /// @return Offset of the closing `]`, or npos when malformed.
        /// @throws None.
        std::size_t find_internal_subset_end(
            std::string_view source,
            std::size_t subset_content_start)
        {
            std::size_t conditional_depth = 0;
            char active_quote = '\0';
            for (std::size_t position = subset_content_start;
                 position < source.size();)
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
                    ++conditional_depth;
                    position += 3;
                    continue;
                }
                if (conditional_depth > 0 &&
                    source.substr(position).starts_with("]]>"))
                {
                    --conditional_depth;
                    position += 3;
                    continue;
                }
                if (source[position] == '"' || source[position] == '\'')
                {
                    active_quote = source[position];
                }
                else if (conditional_depth == 0 &&
                         source.substr(position).starts_with("]>"))
                {
                    return position;
                }
                ++position;
            }
            return std::string_view::npos;
        }
    } // namespace

    /// @brief Parses entity declarations and evaluates nested conditional sections.
    ///
    /// @param content Entity declaration text to parse.
    /// @param base_dir Directory used to resolve external entity paths.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void EntityResolver::parse_ent_content(
        const std::string &content,
        const fs::path &base_dir,
        ParseMode mode)
    {
        const std::string_view source(content);
        std::size_t position = 0;
        while (position < source.size())
        {
            if (source.substr(position).starts_with("<!--"))
            {
                position = find_comment_end(source, position);
                if (position == std::string_view::npos)
                {
                    return;
                }
                continue;
            }

            if (source.substr(position).starts_with("<!["))
            {
                const std::size_t condition_start = position + 3;
                const std::size_t delimiter =
                    find_condition_delimiter(source, condition_start);
                if (delimiter == std::string_view::npos)
                {
                    return;
                }
                const std::size_t section_end =
                    find_conditional_section_end(source, delimiter + 1);
                if (section_end == std::string_view::npos)
                {
                    return;
                }

                if (mode != ParseMode::UnconditionalOnly)
                {
                    const std::string condition = uppercase_ascii(trim_ascii(
                        expand(std::string(
                            source.substr(condition_start, delimiter - condition_start)))));
                    if (condition == "INCLUDE")
                    {
                        parse_ent_content(
                            std::string(source.substr(
                                delimiter + 1, section_end - delimiter - 1)),
                            base_dir,
                            ParseMode::All);
                    }
                }
                position = section_end + 3;
                continue;
            }

            if (!source.substr(position).starts_with("<!ENTITY") ||
                (position + 8 < source.size() &&
                 !std::isspace(static_cast<unsigned char>(source[position + 8]))))
            {
                ++position;
                continue;
            }

            const std::size_t declaration_end =
                find_entity_declaration_end(source, position);
            if (declaration_end == std::string_view::npos)
            {
                return;
            }
            const std::string declaration(
                source.substr(position + 8, declaration_end - position - 8));
            position = declaration_end + 1;

            std::size_t value_start =
                declaration.find_first_not_of(" \t\r\n");
            if (value_start == std::string::npos)
            {
                continue;
            }

            bool is_parameter = false;
            if (declaration[value_start] == '%')
            {
                is_parameter = true;
                value_start =
                    declaration.find_first_not_of(" \t\r\n", value_start + 1);
                if (value_start == std::string::npos)
                {
                    continue;
                }
            }

            const std::size_t name_end =
                declaration.find_first_of(" \t\r\n", value_start);
            if (name_end == std::string::npos)
            {
                continue;
            }
            const std::string name =
                declaration.substr(value_start, name_end - value_start);
            value_start =
                declaration.find_first_not_of(" \t\r\n", name_end);
            if (value_start == std::string::npos)
            {
                continue;
            }

            if (declaration.compare(value_start, 6, "SYSTEM") == 0)
            {
                const std::size_t path_quote =
                    declaration.find_first_of("\"'", value_start + 6);
                if (path_quote != std::string::npos && !base_dir.empty())
                {
                    const char quote = declaration[path_quote];
                    const std::size_t path_end =
                        declaration.find(quote, path_quote + 1);
                    if (path_end != std::string::npos)
                    {
                        load_ent_file(
                            base_dir / declaration.substr(
                                path_quote + 1, path_end - path_quote - 1),
                            mode);
                    }
                }
                continue;
            }

            if (mode == ParseMode::ConditionalsOnly)
            {
                continue;
            }

            const char quote = declaration[value_start];
            if (quote != '"' && quote != '\'')
            {
                continue;
            }
            const std::size_t value_end = declaration.find(quote, value_start + 1);
            if (value_end == std::string::npos)
            {
                continue;
            }
            std::string value =
                declaration.substr(value_start + 1, value_end - value_start - 1);
            if (is_parameter && init_system_pinned_ &&
                (name == "sysv" || name == "systemd"))
                continue;
            entities_[is_parameter ? "%" + name : name] = std::move(value);
        }
    }

    /// @brief Loads entity declarations from one external entity file.
    ///
    /// @param ent_path Entity file to parse; missing files are ignored.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void EntityResolver::load_ent_file(
        const std::filesystem::path &ent_path,
        ParseMode mode)
    {
        if (!fs::exists(ent_path) || !fs::is_regular_file(ent_path))
        {
            return;
        }

        std::ifstream input(ent_path);
        std::stringstream buffer;
        buffer << input.rdbuf();
        parse_ent_content(buffer.str(), ent_path.parent_path(), mode);
    }

    /// @brief Loads declarations from an XML document's internal DOCTYPE subset.
    ///
    /// @param raw_xml XML content containing an optional internal subset.
    /// @param base_dir Directory used to resolve external entity paths.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void EntityResolver::load_inline_doctype(
        const std::string &raw_xml,
        const std::filesystem::path &base_dir)
    {
        const std::string_view source(raw_xml);
        const std::size_t doctype_start = source.find("<!DOCTYPE");
        if (doctype_start == std::string_view::npos)
        {
            return;
        }
        const std::size_t subset_start =
            find_internal_subset_start(source, doctype_start);
        if (subset_start == std::string_view::npos)
        {
            return;
        }
        const std::size_t subset_end =
            find_internal_subset_end(source, subset_start + 1);
        if (subset_end == std::string_view::npos)
        {
            return;
        }
        const std::string subset(
            source.substr(subset_start + 1, subset_end - subset_start - 1));
        parse_ent_content(subset, base_dir, ParseMode::UnconditionalOnly);
        parse_ent_content(subset, base_dir, ParseMode::ConditionalsOnly);
    }

    /// @brief Pins the init-system revision switches used by marked sections.
    ///
    /// @param init_system `sysv` or `systemd`; other values leave defaults intact.
    /// @throws None.
    void EntityResolver::set_init_system(std::string_view init_system)
    {
        if (init_system != "sysv" && init_system != "systemd")
            return;
        const bool sysv = init_system == "sysv";
        entities_["%sysv"] = sysv ? "INCLUDE" : "IGNORE";
        entities_["%systemd"] = sysv ? "IGNORE" : "INCLUDE";
        init_system_pinned_ = true;
    }

    /// @brief Loads all entity files beneath a book root in deterministic order.
    ///
    /// @param book_root Directory containing DocBook entity files.
    /// @return None.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void EntityResolver::load_book_entities(const std::filesystem::path &book_root)
    {
        if (!fs::exists(book_root))
        {
            return;
        }

        std::vector<fs::path> entity_paths;
        for (const auto &entry : fs::recursive_directory_iterator(book_root))
        {
            if (entry.is_regular_file() && entry.path().extension() == ".ent")
            {
                entity_paths.push_back(entry.path());
            }
        }
        std::sort(entity_paths.begin(), entity_paths.end());
        for (const fs::path &entity_path : entity_paths)
        {
            load_ent_file(entity_path, ParseMode::UnconditionalOnly);
        }
        for (const fs::path &entity_path : entity_paths)
        {
            load_ent_file(entity_path, ParseMode::ConditionalsOnly);
        }

        // git-version.sh normally generates these; fill in each missing one
        // individually so a partially generated set stays usable.
        if (!entities_.contains("version"))
        {
            const auto systemd_it = entities_.find("%systemd");
            const std::string fallback_version =
                (systemd_it != entities_.end() && systemd_it->second == "INCLUDE")
                    ? "systemd"
                    : "sysv";
            entities_.emplace("version", fallback_version);
        }
        entities_.emplace("versiond", entities_.at("version"));
        entities_.emplace("releasedate", "development");
        entities_.emplace("copyrightdate", "1999-2026");
    }

    /// @brief Expands declared general and parameter entities in XML content.
    ///
    /// @param raw_xml XML text containing entity references.
    /// @return XML text with known entity references expanded.
    /// @throws None.
    std::string EntityResolver::expand(const std::string &raw_xml) const
    {
        // Hand-written scanner equivalent to the pattern (&|%)([A-Za-z0-9._-]+);
        // std::regex was the dominant cost of loading a book.
        const auto is_name_character = [](char character)
        {
            return std::isalnum(static_cast<unsigned char>(character)) != 0 ||
                   character == '.' || character == '_' || character == '-';
        };
        std::string result = raw_xml;
        std::string key;
        for (int pass = 0; pass < 8; ++pass)
        {
            bool replaced = false;
            std::string next;
            next.reserve(result.size());
            std::size_t position = 0;
            while (position < result.size())
            {
                const std::size_t marker = result.find_first_of("&%", position);
                if (marker == std::string::npos)
                {
                    next.append(result, position, std::string::npos);
                    break;
                }
                next.append(result, position, marker - position);
                std::size_t name_end = marker + 1;
                while (name_end < result.size() && is_name_character(result[name_end]))
                    ++name_end;
                if (name_end == marker + 1 || name_end >= result.size() ||
                    result[name_end] != ';')
                {
                    next.push_back(result[marker]);
                    position = marker + 1;
                    continue;
                }
                key.clear();
                if (result[marker] == '%')
                    key.push_back('%');
                key.append(result, marker + 1, name_end - marker - 1);
                if (const auto found = entities_.find(key); found != entities_.end())
                {
                    next += found->second;
                    replaced = true;
                }
                else
                {
                    next.append(result, marker, name_end + 1 - marker);
                }
                position = name_end + 1;
            }
            result = std::move(next);
            if (!replaced)
                break;
        }
        return result;
    }
} // namespace alfs::parser
