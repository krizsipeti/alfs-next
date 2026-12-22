#include "alfs/parser/EntityResolver.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "EntityResolverDetail.hpp"

namespace fs = std::filesystem;

namespace alfs::parser
{
using namespace detail;

namespace
{
/// @brief Year this program was configured (CMake, honoring SOURCE_DATE_EPOCH), the end of
///        the default `copyrightdate` entity when the book's generated one is missing.
#ifdef ALFS_BUILD_YEAR
constexpr std::string_view kBuildYear = ALFS_BUILD_YEAR;
#else
constexpr std::string_view kBuildYear = "2026";
#endif

/// @brief Deepest chain of entity files including each other.
constexpr std::size_t kMaxEntityFileDepth = 32;

/// @brief Largest text expand() produces; past it the remaining references stay unexpanded.
constexpr std::size_t kMaxExpandedBytes = std::size_t{64} * 1024 * 1024;

/// @brief Tells whether a path lies inside a directory, by its normalized components.
/// @param path Absolute, normalized path.
/// @param root Absolute, normalized directory.
/// @return True when @p path is @p root or below it.
/// @throws None.
bool is_within(const fs::path &path, const fs::path &root)
{
    auto component = path.begin();
    for (const fs::path &root_component : root)
    {
        if (root_component.empty())
            continue; // a trailing separator
        if (component == path.end() || *component != root_component)
            return false;
        ++component;
    }
    return true;
}

/// @brief Trims ASCII whitespace from both ends of a string.
///
/// @param value Text to normalize.
/// @return The trimmed text.
/// @throws None.
std::string trim_ascii(const std::string &value)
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
    std::ranges::transform(value, value.begin(), [](unsigned char character)
                           { return static_cast<char>(std::toupper(character)); });
    return value;
}

/// @brief Finds the opening bracket of a DOCTYPE internal subset.
///
/// @param source XML document text.
/// @param doctype_start Offset of `<!DOCTYPE`.
/// @return Offset of the subset's opening `[`, or npos when absent.
/// @throws None.
std::size_t find_internal_subset_start(std::string_view source, std::size_t doctype_start)
{
    char active_quote = '\0';
    for (std::size_t position = doctype_start + 9; position < source.size(); ++position)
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
std::size_t find_internal_subset_end(std::string_view source, std::size_t subset_content_start)
{
    std::size_t conditional_depth = 0;
    char active_quote = '\0';
    for (std::size_t position = subset_content_start; position < source.size();)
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
        if (conditional_depth > 0 && source.substr(position).starts_with("]]>"))
        {
            --conditional_depth;
            position += 3;
            continue;
        }
        if (source[position] == '"' || source[position] == '\'')
        {
            active_quote = source[position];
        }
        else if (conditional_depth == 0 && source.substr(position).starts_with("]>"))
        {
            return position;
        }
        ++position;
    }
    return std::string_view::npos;
}
} // namespace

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
            const std::ifstream input(path);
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
    [[nodiscard]] bool is_known_no_op(const fs::path &path, ParseMode mode,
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
    void remember_no_op(const fs::path &path, ParseMode mode,
                        const std::shared_ptr<const EntityMap> &frozen, bool init_system_pinned)
    {
        no_op_replays_.emplace(NoOpKey{path.native(), mode, frozen.get(), init_system_pinned},
                               frozen);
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
void EntityResolver::parse_ent_content(std::string_view content, const fs::path &base_dir,
                                       ParseMode mode)
{
    execute_statements(Statement::parse(content, base_dir), mode);
}

/// @brief Applies parsed statements to this resolver.
///
/// @param statements Statements produced from one entity file or subset.
/// @param mode Controls unconditional vs. conditional section evaluation.
/// @throws std::filesystem::filesystem_error If an external file cannot be read.
void EntityResolver::execute_statements(const std::vector<Statement> &statements, ParseMode mode)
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
            if (!pinned_entities_.empty() && pinned_entities_.contains(statement.name))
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
void EntityResolver::load_ent_file(const std::filesystem::path &ent_path, ParseMode mode)
{
    if (!statement_cache_)
    {
        statement_cache_ = std::make_shared<StatementCache>();
    }
    // A SYSTEM path ("../../general.ent") may leave the page's directory but
    // never the book; once the book root is known, files outside it are ignored.
    std::error_code error;
    const fs::path normalized = fs::absolute(ent_path, error).lexically_normal();
    if (error || (!entity_root_.empty() && !is_within(normalized, entity_root_)))
    {
        return;
    }
    // A file that includes itself (directly or through others) is read once per chain.
    if (std::ranges::find(loading_files_, normalized.native()) != loading_files_.end() ||
        loading_files_.size() >= kMaxEntityFileDepth)
    {
        return;
    }
    const std::vector<Statement> *statements = statement_cache_->statements_for(ent_path);
    if (statements == nullptr)
    {
        return;
    }
    // Pages re-include the book's shared entity files from their DOCTYPE;
    // on an unchanged state that replay is a proven no-op. Pinned entities are
    // not part of that state, so a resolver with pins never uses or adds memos.
    const bool memoizable =
        entities_.empty() && frozen_entities_ != nullptr && pinned_entities_.empty();
    if (memoizable &&
        statement_cache_->is_known_no_op(ent_path, mode, frozen_entities_, init_system_pinned_))
    {
        return;
    }
    loading_files_.push_back(normalized.native());
    struct PopOnExit
    {
        std::vector<std::string> &files;
        PopOnExit(const PopOnExit &) = delete;
        PopOnExit &operator=(const PopOnExit &) = delete;
        PopOnExit(PopOnExit &&) = delete;
        PopOnExit &operator=(PopOnExit &&) = delete;
        explicit PopOnExit(std::vector<std::string> &stack)
            : files(stack)
        {
        }
        ~PopOnExit() { files.pop_back(); }
    };
    const PopOnExit pop_on_exit(loading_files_);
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
void EntityResolver::load_inline_doctype(const std::string &raw_xml,
                                         const std::filesystem::path &base_dir)
{
    const std::string_view source(raw_xml);
    const std::size_t doctype_start = source.find("<!DOCTYPE");
    if (doctype_start == std::string_view::npos)
    {
        return;
    }
    const std::size_t subset_start = find_internal_subset_start(source, doctype_start);
    if (subset_start == std::string_view::npos)
    {
        return;
    }
    const std::size_t subset_end = find_internal_subset_end(source, subset_start + 1);
    if (subset_end == std::string_view::npos)
    {
        return;
    }
    const std::vector<Statement> statements =
        Statement::parse(source.substr(subset_start + 1, subset_end - subset_start - 1), base_dir);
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

void EntityResolver::pin_entity(const std::string &name, std::string value)
{
    assign_entity(name, std::move(value));
    pinned_entities_.insert(name);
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
    entity_root_ = fs::absolute(book_root).lexically_normal();

    std::vector<fs::path> entity_paths;
    for (const auto &entry : fs::recursive_directory_iterator(book_root))
    {
        if (entry.is_regular_file() && entry.path().extension() == ".ent")
        {
            entity_paths.push_back(entry.path());
        }
    }
    std::ranges::sort(entity_paths);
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
        assign_default_entity("version",
                              systemd != nullptr && *systemd == "INCLUDE" ? "systemd" : "sysv");
    }
    assign_default_entity("versiond", *find_entity("version"));
    assign_default_entity("releasedate", "development");
    assign_default_entity("copyrightdate", "1999-" + std::string(kBuildYear));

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
        return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '.' ||
               character == '_' || character == '-';
    };
    std::string result = raw_xml;
    std::string key;
    for (int pass = 0; pass < 8; ++pass)
    {
        bool replaced = false;
        std::string next;
        next.reserve(result.size());
        std::size_t position = 0;
        bool too_large = false;
        while (position < result.size())
        {
            if (next.size() > kMaxExpandedBytes)
            {
                too_large = true; // entities that expand to each other many times over
                break;
            }
            const std::size_t marker = result.find_first_of("&%", position);
            if (marker == std::string::npos)
            {
                next.append(result, position);
                break;
            }
            next.append(result, position, marker - position);
            std::size_t name_end = marker + 1;
            while (name_end < result.size() && is_name_character(result[name_end]))
                ++name_end;
            if (name_end == marker + 1 || name_end >= result.size() || result[name_end] != ';')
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
        if (too_large)
            break; // keep the last pass that stayed within the limit
        result = std::move(next);
        if (!replaced)
            break;
    }
    return result;
}

std::string book_entity_value(const std::filesystem::path &book_root, const std::string &name)
{
    EntityResolver entities;
    entities.load_book_entities(book_root);
    const std::string reference = "&" + name + ";";
    const std::string value = entities.expand(reference);
    // An unknown entity stays a reference.
    return value.find('&') == std::string::npos ? value : std::string();
}
} // namespace alfs::parser
