#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alfs::parser
{
/// @brief Loads DocBook entities and expands entity references in XML content.
class EntityResolver
{
public:
    /// @brief Controls which declarations are processed while parsing entity text.
    enum class ParseMode
    {
        UnconditionalOnly,
        ConditionalsOnly,
        All
    };

    /// @brief Loads entity declarations from one external entity file.
    ///
    /// @param ent_path Entity file to parse; missing files are ignored.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void load_ent_file(const std::filesystem::path &ent_path, ParseMode mode = ParseMode::All);

    /// @brief Pins the `%sysv` / `%systemd` revision switches to an init system.
    ///
    /// @details The books normally get these switches from a generated
    /// `conditional.ent`; that file is usually absent from a plain checkout
    /// or may be stale. Once pinned, later declarations of the two
    /// parameter entities are ignored so the configured init system decides
    /// which `<![ %sysv; [ ... ]]>` sections are active (for example the
    /// `&version;` string written to /etc/os-release).
    ///
    /// @param init_system `sysv` or `systemd`; any other value is ignored.
    /// @throws None.
    void set_init_system(std::string_view init_system);

    /// @brief Sets an entity to a value that later declarations cannot change.
    ///
    /// @details Used for version overrides: pinned before the book's entity
    /// files are loaded, the value wins over the book's own declaration, so
    /// every entity built from it (URLs, file names) and every page that
    /// references it follows.
    ///
    /// @param name General entity name without `&` and `;`.
    /// @param value Replacement text.
    /// @throws std::bad_alloc If the entity table cannot grow.
    void pin_entity(const std::string &name, std::string value);

    /// @brief Loads all entity files beneath a book root in deterministic order.
    ///
    /// @param book_root Directory containing DocBook entity files.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void load_book_entities(const std::filesystem::path &book_root);

    /// @brief Loads declarations from an XML document's internal DOCTYPE subset.
    ///
    /// @param raw_xml XML content containing an optional internal subset.
    /// @param base_dir Directory used to resolve external entity paths.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void load_inline_doctype(const std::string &raw_xml,
                             const std::filesystem::path &base_dir = {});

    /// @brief Expands declared general and parameter entities in XML content.
    ///
    /// @param raw_xml XML text containing entity references.
    /// @return XML text with known entity references expanded.
    /// @throws None.
    std::string expand(const std::string &raw_xml) const;

private:
    /// @brief One parsed entity-file statement (declaration, external reference,
    /// or conditional section); defined in the internal EntityResolverDetail.hpp.
    struct Statement;

    /// @brief Per-file cache of parsed statements shared by copies of a resolver.
    class StatementCache;

    /// @brief Entity name to value map; parameter entities carry a `%` prefix.
    using EntityMap = std::unordered_map<std::string, std::string>;

    /// @brief Parses entity declarations and evaluates nested conditional sections.
    ///
    /// @param content Entity declaration text to parse.
    /// @param base_dir Directory used to resolve external entity paths.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
    void parse_ent_content(std::string_view content, const std::filesystem::path &base_dir,
                           ParseMode mode = ParseMode::All);

    /// @brief Applies parsed statements to this resolver.
    ///
    /// @param statements Statements produced from one entity file or subset.
    /// @param mode Controls unconditional vs. conditional section evaluation.
    /// @throws std::filesystem::filesystem_error If an external file cannot be read.
    void execute_statements(const std::vector<Statement> &statements, ParseMode mode);

    /// @brief Looks up an entity in this resolver and its frozen parent layer.
    ///
    /// @param name Entity name, with a `%` prefix for parameter entities.
    /// @return Pointer to the visible value, or nullptr when undeclared.
    /// @throws None.
    [[nodiscard]] const std::string *find_entity(const std::string &name) const;

    /// @brief Declares or overrides an entity value.
    ///
    /// @details A value equal to the inherited one is not copied into the
    /// local layer, so re-reading shared entity files from page DOCTYPEs
    /// stays cheap.
    ///
    /// @param name Entity name, with a `%` prefix for parameter entities.
    /// @param value Replacement text.
    /// @throws std::bad_alloc If the local layer cannot grow.
    void assign_entity(const std::string &name, std::string value);

    /// @brief Declares an entity only when no visible value exists yet.
    ///
    /// @param name Entity name.
    /// @param value Default replacement text.
    /// @throws std::bad_alloc If the local layer cannot grow.
    void assign_default_entity(const std::string &name, std::string value);

    /// @brief Moves the local layer into an immutable shared layer.
    ///
    /// @details Copies made afterwards (one per book page) share the frozen
    /// book entities instead of duplicating them.
    ///
    /// @throws std::bad_alloc If the merged layer cannot be allocated.
    void freeze();

    /// @brief Book root from load_book_entities(); entity files outside it are ignored.
    std::filesystem::path entity_root_;

    /// @brief Entity files being read, outermost first, to stop include cycles.
    std::vector<std::string> loading_files_;

    /// @brief Whether set_init_system() pinned the init revision switches.
    bool init_system_pinned_ = false;

    /// @brief Entities set by pin_entity(); declarations of them are ignored.
    std::unordered_set<std::string> pinned_entities_;

    /// @brief Immutable entities shared with copies of this resolver.
    std::shared_ptr<const EntityMap> frozen_entities_;

    /// @brief Entities declared since the last freeze, with defaults for
    /// init and branch revisions.
    EntityMap entities_{{"%systemd", "INCLUDE"},
                        {"%sysv", "IGNORE"},
                        {"%development", "INCLUDE"},
                        {"%release", "IGNORE"}};

    /// @brief Parsed entity files keyed by normalized path, shared by copies.
    std::shared_ptr<StatementCache> statement_cache_;
};

/// @brief Reads one entity's value from a book's `.ent` files.
///
/// @param book_root Book checkout.
/// @param name Entity name, such as `linux-version`.
/// @return The expanded value, or an empty string when the book does not define it.
/// @throws std::runtime_error When an entity file cannot be read.
[[nodiscard]] std::string book_entity_value(const std::filesystem::path &book_root,
                                            const std::string &name);
} // namespace alfs::parser
