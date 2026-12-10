#pragma once
#include <filesystem>
#include <string>
#include <unordered_map>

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
        void load_ent_file(
            const std::filesystem::path &ent_path,
            ParseMode mode = ParseMode::All);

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
        void load_inline_doctype(
            const std::string &raw_xml,
            const std::filesystem::path &base_dir = {});

        /// @brief Expands declared general and parameter entities in XML content.
        ///
        /// @param raw_xml XML text containing entity references.
        /// @return XML text with known entity references expanded.
        /// @throws None.
        std::string expand(const std::string &raw_xml) const;

    private:
        /// @brief Parses declarations and evaluates nested conditional marked sections.
        ///
        /// @param content Entity declaration text to parse.
        /// @param base_dir Directory used to resolve external entity paths.
        /// @param mode Controls unconditional vs. conditional section evaluation.
        /// @throws std::filesystem::filesystem_error If a filesystem operation fails.
        void parse_ent_content(
            const std::string &content,
            const std::filesystem::path &base_dir,
            ParseMode mode = ParseMode::All);

        /// @brief Maps entity names to values, with defaults for init and branch revisions.
        std::unordered_map<std::string, std::string> entities_{
            {"%systemd", "INCLUDE"},
            {"%sysv", "IGNORE"},
            {"%development", "INCLUDE"},
            {"%release", "IGNORE"}};
    };
} // namespace alfs::parser
