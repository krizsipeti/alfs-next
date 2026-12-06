#include "alfs/parser/BookArtifactHelpers.hpp"

#include <cctype>

namespace alfs::parser::BookArtifactHelpers
{
std::string normalize_name(std::string_view text)
{
    std::string normalized;
    for (const unsigned char character : text)
    {
        if (std::isalnum(character) != 0)
            normalized.push_back(
                static_cast<char>(std::tolower(character)));
    }
    return normalized;
}

std::string trim_text(std::string text)
{
    const std::size_t first =
        text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const std::size_t last =
        text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

} // namespace alfs::parser::BookArtifactHelpers
