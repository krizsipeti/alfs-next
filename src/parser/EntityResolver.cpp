#include "alfs/parser/EntityResolver.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <tuple>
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
        fs::path path;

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
        static std::vector<Statement> parse(std::string_view source, const fs::path &base_dir);
    };

    /// @brief Parses declarations, external references, and conditional sections.
    ///
    /// @param source Entity declaration text.
    /// @param base_dir Directory for relative `SYSTEM` paths; empty disables them.
    /// @return Statements in document order.
    /// @throws std::bad_alloc If the statement list cannot grow.
    std::vector<EntityResolver::Statement> EntityResolver::Statement::parse(
        std::string_view source,
        const fs::path &base_dir)
    {
        constexpr std::string_view kWhitespace = " \t\r\n";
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
                const std::size_t condition_start = position + 3;
                const std::size_t delimiter =
                    find_condition_delimiter(source, condition_start);
                if (delimiter == std::string_view::npos)
                {
                    return statements;
                }
                const std::size_t section_end =
                    find_conditional_section_end(source, delimiter + 1);
                if (section_end == std::string_view::npos)
                {
                    return statements;
                }
                Statement section;
                section.kind = Kind::ConditionalSection;
                section.name = std::string(
                    source.substr(condition_start, delimiter - condition_start));
                section.body = parse(
                    source.substr(delimiter + 1, section_end - delimiter - 1), base_dir);
                statements.push_back(std::move(section));
                position = section_end + 3;
                continue;
            }

            if (!rest.starts_with("<!ENTITY") ||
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
                return statements;
            }
            const std::string_view declaration =
                source.substr(position + 8, declaration_end - position - 8);
            position = declaration_end + 1;

            std::size_t value_start = declaration.find_first_not_of(kWhitespace);
            if (value_start == std::string_view::npos)
            {
                continue;
            }

            bool is_parameter = false;
            if (declaration[value_start] == '%')
            {
                is_parameter = true;
                value_start = declaration.find_first_not_of(kWhitespace, value_start + 1);
                if (value_start == std::string_view::npos)
                {
                    continue;
                }
            }

            const std::size_t name_end = declaration.find_first_of(kWhitespace, value_start);
            if (name_end == std::string_view::npos)
            {
                continue;
            }
            const std::string_view name = declaration.substr(value_start, name_end - value_start);
            value_start = declaration.find_first_not_of(kWhitespace, name_end);
            if (value_start == std::string_view::npos)
            {
                continue;
            }

            if (declaration.substr(value_start).starts_with("SYSTEM"))
            {
                const std::size_t path_quote = declaration.find_first_of("\"'", value_start + 6);
                if (path_quote != std::string_view::npos && !base_dir.empty())
                {
                    const char quote = declaration[path_quote];
                    const std::size_t path_end = declaration.find(quote, path_quote + 1);
                    if (path_end != std::string_view::npos)
                    {
                        Statement external;
                        external.kind = Kind::ExternalFile;
                        external.path = base_dir / std::string(declaration.substr(
                                                       path_quote + 1, path_end - path_quote - 1));
                        statements.push_back(std::move(external));
                    }
                }
                continue;
            }

            const char quote = declaration[value_start];
            if (quote != '"' && quote != '\'')
            {
                continue;
            }
            const std::size_t value_end = declaration.find(quote, value_start + 1);
            if (value_end == std::string_view::npos)
            {
                continue;
            }
            Statement entity;
            entity.kind = Kind::Declaration;
            entity.is_parameter = is_parameter;
            entity.name = is_parameter ? "%" + std::string(name) : std::string(name);
            entity.value = std::string(
                declaration.substr(value_start + 1, value_end - value_start - 1));
            statements.push_back(std::move(entity));
        }
        return statements;
    }

    /// @brief Caches parsed entity files so each file is read and parsed once per run.
    ///
    /// @details Shared by copies of one resolver (one copy per book page). Not
    /// thread-safe: book loading is single-threaded.
    class EntityResolver::StatementCache
    {
    public:
        /// @brief Returns the parsed statements of an entity file.
        ///
        /// @param path Entity file path exactly as referenced (used as cache key).
        /// @return Cached statements, or nullptr when the file is missing or not regular.
        /// @throws std::filesystem::filesystem_error If a filesystem query fails.
        const std::vector<Statement> *statements_for(const fs::path &path)
        {
            auto [entry, inserted] = files_.try_emplace(path.native());
            if (inserted && fs::exists(path) && fs::is_regular_file(path))
            {
                std::ifstream input(path);
                std::stringstream buffer;
                buffer << input.rdbuf();
                entry->second = Statement::parse(buffer.str(), path.parent_path());
            }
            return entry->second ? &*entry->second : nullptr;
        }

        /// @brief Tells whether replaying a file on this exact state changed nothing before.
        ///
        /// @details Valid only for resolvers whose local layer is empty: their
        /// whole state is then the frozen layer plus the init pin, so an
        /// earlier no-op replay on the same state is a no-op again.
        ///
        /// @param path Entity file path as referenced.
        /// @param mode Parse mode of the replay.
        /// @param frozen Frozen layer of the resolver.
        /// @param init_system_pinned Init pin of the resolver.
        /// @return True when the replay can be skipped.
        /// @throws None.
        [[nodiscard]] bool is_known_no_op(
            const fs::path &path,
            ParseMode mode,
            const std::shared_ptr<const EntityMap> &frozen,
            bool init_system_pinned) const
        {
            return no_op_replays_.contains(
                NoOpKey{path.native(), mode, frozen.get(), init_system_pinned});
        }

        /// @brief Records that replaying a file on this exact state changed nothing.
        ///
        /// @param path Entity file path as referenced.
        /// @param mode Parse mode of the replay.
        /// @param frozen Frozen layer of the resolver; kept alive so its address stays unique.
        /// @param init_system_pinned Init pin of the resolver.
        /// @throws std::bad_alloc If the memo cannot grow.
        void remember_no_op(
            const fs::path &path,
            ParseMode mode,
            const std::shared_ptr<const EntityMap> &frozen,
            bool init_system_pinned)
        {
            no_op_replays_.emplace(
                NoOpKey{path.native(), mode, frozen.get(), init_system_pinned}, frozen);
        }

    private:
        /// @brief Identity of a replay: file, mode, and complete resolver state.
        using NoOpKey = std::tuple<std::string, ParseMode, const EntityMap *, bool>;

        /// @brief Parsed statements keyed by path; std::nullopt marks missing files.
        std::unordered_map<std::string, std::optional<std::vector<Statement>>> files_;

        /// @brief Replays known to leave the state unchanged, retaining their frozen layers.
        std::map<NoOpKey, std::shared_ptr<const EntityMap>> no_op_replays_;
    };

    /// @brief Parses entity declarations and evaluates nested conditional sections.
    ///
    /// @param content Entity declaration text to parse.
    /// @param base_dir Directory used to resolve external entity paths.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void EntityResolver::parse_ent_content(
        std::string_view content,
        const fs::path &base_dir,
        ParseMode mode)
    {
        execute_statements(Statement::parse(content, base_dir), mode);
    }

    /// @brief Applies parsed statements to this resolver.
    ///
    /// @param statements Statements produced from one entity file or subset.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If an external file cannot be read.
    void EntityResolver::execute_statements(
        const std::vector<Statement> &statements,
        ParseMode mode)
    {
        for (const Statement &statement : statements)
        {
            switch (statement.kind)
            {
            case Statement::Kind::ConditionalSection:
                if (mode != ParseMode::UnconditionalOnly &&
                    uppercase_ascii(trim_ascii(expand(statement.name))) == "INCLUDE")
                {
                    execute_statements(statement.body, ParseMode::All);
                }
                break;
            case Statement::Kind::ExternalFile:
                load_ent_file(statement.path, mode);
                break;
            case Statement::Kind::Declaration:
                if (mode == ParseMode::ConditionalsOnly)
                {
                    break;
                }
                if (statement.is_parameter && init_system_pinned_ &&
                    (statement.name == "%sysv" || statement.name == "%systemd"))
                {
                    break;
                }
                assign_entity(statement.name, statement.value);
                break;
            }
        }
    }

    /// @brief Looks up an entity in this resolver and its frozen parent layer.
    ///
    /// @param name Entity name, with a `%` prefix for parameter entities.
    /// @return Pointer to the visible value, or nullptr when undeclared.
    /// @throws None.
    const std::string *EntityResolver::find_entity(const std::string &name) const
    {
        if (const auto local = entities_.find(name); local != entities_.end())
        {
            return &local->second;
        }
        if (frozen_entities_)
        {
            if (const auto frozen = frozen_entities_->find(name); frozen != frozen_entities_->end())
            {
                return &frozen->second;
            }
        }
        return nullptr;
    }

    /// @brief Declares or overrides an entity value.
    ///
    /// @param name Entity name, with a `%` prefix for parameter entities.
    /// @param value Replacement text.
    /// @throws std::bad_alloc If the local layer cannot grow.
    void EntityResolver::assign_entity(const std::string &name, std::string value)
    {
        if (const auto local = entities_.find(name); local != entities_.end())
        {
            local->second = std::move(value);
            return;
        }
        if (frozen_entities_)
        {
            const auto frozen = frozen_entities_->find(name);
            if (frozen != frozen_entities_->end() && frozen->second == value)
            {
                return;
            }
        }
        entities_.emplace(name, std::move(value));
    }

    /// @brief Declares an entity only when no visible value exists yet.
    ///
    /// @param name Entity name.
    /// @param value Default replacement text.
    /// @throws std::bad_alloc If the local layer cannot grow.
    void EntityResolver::assign_default_entity(const std::string &name, std::string value)
    {
        if (find_entity(name) == nullptr)
        {
            entities_.emplace(name, std::move(value));
        }
    }

    /// @brief Moves the local layer into an immutable shared layer.
    ///
    /// @throws std::bad_alloc If the merged layer cannot be allocated.
    void EntityResolver::freeze()
    {
        if (entities_.empty())
        {
            return;
        }
        if (!frozen_entities_)
        {
            frozen_entities_ = std::make_shared<const EntityMap>(std::move(entities_));
        }
        else
        {
            EntityMap merged = *frozen_entities_;
            for (auto &[name, value] : entities_)
            {
                merged.insert_or_assign(name, std::move(value));
            }
            frozen_entities_ = std::make_shared<const EntityMap>(std::move(merged));
        }
        entities_.clear();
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
        if (!statement_cache_)
        {
            statement_cache_ = std::make_shared<StatementCache>();
        }
        const std::vector<Statement> *statements = statement_cache_->statements_for(ent_path);
        if (statements == nullptr)
        {
            return;
        }
        // Pages re-include the book's shared entity files from their DOCTYPE;
        // on an unchanged state that replay is a proven no-op.
        const bool memoizable = entities_.empty() && frozen_entities_ != nullptr;
        if (memoizable && statement_cache_->is_known_no_op(
                              ent_path, mode, frozen_entities_, init_system_pinned_))
        {
            return;
        }
        execute_statements(*statements, mode);
        if (memoizable && entities_.empty())
        {
            statement_cache_->remember_no_op(ent_path, mode, frozen_entities_, init_system_pinned_);
        }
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
        const std::vector<Statement> statements = Statement::parse(
            source.substr(subset_start + 1, subset_end - subset_start - 1), base_dir);
        execute_statements(statements, ParseMode::UnconditionalOnly);
        execute_statements(statements, ParseMode::ConditionalsOnly);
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
        assign_entity("%sysv", sysv ? "INCLUDE" : "IGNORE");
        assign_entity("%systemd", sysv ? "IGNORE" : "INCLUDE");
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
        if (find_entity("version") == nullptr)
        {
            const std::string *systemd = find_entity("%systemd");
            assign_default_entity(
                "version", systemd != nullptr && *systemd == "INCLUDE" ? "systemd" : "sysv");
        }
        assign_default_entity("versiond", *find_entity("version"));
        assign_default_entity("releasedate", "development");
        assign_default_entity("copyrightdate", "1999-2026");

        // Every page copies this resolver; share the book entities instead.
        freeze();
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
                if (const std::string *found = find_entity(key))
                {
                    next += *found;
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
