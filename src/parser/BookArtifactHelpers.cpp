#include "alfs/parser/BookArtifactHelpers.hpp"

#include <algorithm>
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

bool has_grouped_package_loop(
    const core::PackageNode &node,
    const std::vector<std::string> &package_filenames)
{
    if (package_filenames.empty())
        return false;
    return std::any_of(
        node.steps.begin(),
        node.steps.end(),
        [](const core::BuildStep &step)
        {
            return std::any_of(
                step.commands.begin(),
                step.commands.end(),
                [](const std::string &command)
                {
                    return command.find("for package in") !=
                           std::string::npos;
                });
        });
}

} // namespace alfs::parser::BookArtifactHelpers
