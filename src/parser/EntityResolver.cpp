#include "alfs/parser/EntityResolver.hpp"
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace alfs::parser
{
    void EntityResolver::parse_ent_content(const std::string &content, const fs::path &base_dir)
    {
        size_t pos = 0;
        while ((pos = content.find("<!ENTITY", pos)) != std::string::npos)
        {
            size_t end_decl = pos + 8;
            char active_quote = '\0';
            for (; end_decl < content.size(); ++end_decl)
            {
                const char ch = content[end_decl];
                if (active_quote != '\0')
                {
                    if (ch == active_quote)
                        active_quote = '\0';
                }
                else if (ch == '"' || ch == '\'')
                {
                    active_quote = ch;
                }
                else if (ch == '>')
                {
                    break;
                }
            }
            if (end_decl == content.size())
                break;

            std::string decl = content.substr(pos + 8, end_decl - (pos + 8));
            pos = end_decl + 1;

            size_t i = decl.find_first_not_of(" \t\r\n");
            if (i == std::string::npos)
                continue;

            bool is_param = false;
            if (decl[i] == '%')
            {
                is_param = true;
                i = decl.find_first_not_of(" \t\r\n", i + 1);
                if (i == std::string::npos)
                    continue;
            }

            size_t name_end = decl.find_first_of(" \t\r\n", i);
            if (name_end == std::string::npos)
                continue;

            std::string name = decl.substr(i, name_end - i);
            size_t val_start = decl.find_first_not_of(" \t\r\n", name_end);
            if (val_start == std::string::npos)
                continue;

            if (decl.compare(val_start, 6, "SYSTEM") == 0)
            {
                size_t q1 = decl.find_first_of("\"'", val_start + 6);
                if (q1 != std::string::npos)
                {
                    char quote = decl[q1];
                    size_t q2 = decl.find(quote, q1 + 1);
                    if (q2 != std::string::npos && !base_dir.empty())
                    {
                        std::string rel_file = decl.substr(q1 + 1, q2 - q1 - 1);
                        load_ent_file(base_dir / rel_file);
                    }
                }
                continue;
            }

            char quote = decl[val_start];
            if (quote == '"' || quote == '\'')
            {
                size_t val_end = decl.rfind(quote);
                if (val_end != std::string::npos && val_end > val_start)
                {
                    std::string value = decl.substr(val_start + 1, val_end - val_start - 1);
                    if (is_param)
                    {
                        entities_["%" + name] = std::move(value);
                    }
                    else
                    {
                        entities_[name] = std::move(value);
                    }
                }
            }
        }
    }

    void EntityResolver::load_ent_file(const std::filesystem::path &ent_path)
    {
        if (!fs::exists(ent_path) || !fs::is_regular_file(ent_path))
            return;

        std::ifstream in(ent_path);
        std::stringstream buf;
        buf << in.rdbuf();
        parse_ent_content(buf.str(), ent_path.parent_path());
    }

    void EntityResolver::load_inline_doctype(const std::string &raw_xml, const std::filesystem::path &base_dir)
    {
        size_t dt_start = raw_xml.find("<!DOCTYPE");
        if (dt_start == std::string::npos)
            return;

        size_t bracket_open = raw_xml.find('[', dt_start);
        size_t dt_end = raw_xml.find("]>", dt_start);
        if (bracket_open != std::string::npos && dt_end != std::string::npos && dt_end > bracket_open)
        {
            parse_ent_content(raw_xml.substr(bracket_open + 1, dt_end - bracket_open - 1), base_dir);
        }
    }

    void EntityResolver::load_book_entities(const std::filesystem::path &book_root)
    {
        if (!fs::exists(book_root))
            return;

        for (const auto &entry : fs::recursive_directory_iterator(book_root))
        {
            if (entry.is_regular_file() && entry.path().extension() == ".ent")
            {
                load_ent_file(entry.path());
            }
        }
    }

    std::string EntityResolver::expand(const std::string &raw_xml) const
    {
        std::string result = raw_xml;
        std::regex ref_rx(R"((&|%)([a-zA-Z0-9._-]+);)");

        for (int pass = 0; pass < 8; ++pass)
        {
            bool replaced = false;
            std::string next;
            next.reserve(result.size());
            size_t last_pos = 0;

            auto begin = std::sregex_iterator(result.begin(), result.end(), ref_rx);
            auto end = std::sregex_iterator();
            for (auto it = begin; it != end; ++it)
            {
                next.append(result, last_pos, static_cast<size_t>(it->position()) - last_pos);
                std::string prefix = (*it)[1].str();
                std::string name = (*it)[2].str();
                std::string lookup_key = (prefix == "%") ? ("%" + name) : name;

                if (auto found = entities_.find(lookup_key); found != entities_.end())
                {
                    next += found->second;
                    replaced = true;
                }
                else
                {
                    next += it->str();
                }
                last_pos = static_cast<size_t>(it->position() + it->length());
            }
            next.append(result, last_pos, result.size() - last_pos);
            result = std::move(next);
            if (!replaced)
                break;
        }
        return result;
    }

} // namespace alfs::parser
