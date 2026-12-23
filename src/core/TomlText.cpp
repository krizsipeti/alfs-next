#include "TomlText.hpp"

#include <array>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core::detail
{

std::string toml_quote(std::string_view text)
{
    std::string quoted = "\"";
    for (const char ch : text)
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\')
        {
            quoted += '\\';
            quoted += ch;
        }
        else if (byte < 0x20 || byte == 0x7f)
        {
            std::array<char, 8> escape{};
            static_cast<void>(std::snprintf(escape.data(), escape.size(), "\\u%04x",
                                            static_cast<unsigned int>(byte)));
            quoted += escape.data();
        }
        else
            quoted += ch;
    }
    quoted += '"';
    return quoted;
}

std::string toml_string_array(const std::vector<std::string> &values)
{
    std::string text = "[";
    for (const std::string &value : values)
    {
        if (text.size() > 1)
            text += ", ";
        text += toml_quote(value);
    }
    return text + "]";
}

} // namespace alfs::core::detail
