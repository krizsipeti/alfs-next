#pragma once
#include <filesystem>
#include <string>
#include <unordered_map>

namespace alfs::parser
{
    class EntityResolver
    {
    public:
        void load_ent_file(const std::filesystem::path &ent_path);
        void load_book_entities(const std::filesystem::path &book_root);
        void load_inline_doctype(const std::string &raw_xml, const std::filesystem::path &base_dir = {});

        std::string expand(const std::string &raw_xml) const;

    private:
        void parse_ent_content(const std::string &content, const std::filesystem::path &base_dir);
        std::unordered_map<std::string, std::string> entities_;
    };
} // namespace alfs::parser
