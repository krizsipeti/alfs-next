#include "alfs/parser/BookArtifactHelpers.hpp"

#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

namespace alfs::parser::book_artifact_helpers
{
std::string normalize_name(std::string_view text)
{
    std::string normalized;
    for (const unsigned char character : text)
    {
        if (std::isalnum(character) != 0)
            normalized.push_back(static_cast<char>(std::tolower(character)));
    }
    return normalized;
}

std::string trim_text(std::string_view text)
{
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(first, last - first + 1));
}

bool stage_make_ca_certdata(core::PackageNode &node)
{
    static const std::regex get_switch(R"((\bmake-ca)\s+(?:-g|--get)\b)");
    bool rewritten = false;
    for (core::BuildStep &step : node.steps)
        for (std::string &command : step.commands)
        {
            std::string offline =
                std::regex_replace(command, get_switch, "$1 -C /sources/certdata.txt");
            if (offline != command)
            {
                command = std::move(offline);
                rewritten = true;
            }
        }
    if (rewritten && std::ranges::find(node.artifacts, std::string("certdata.txt"),
                                       &core::SourceArtifact::filename) == node.artifacts.end())
        node.artifacts.push_back({.url = std::string(kCertdataUrl),
                                  .filename = "certdata.txt",
                                  .hash_algo = "",
                                  .checksum = "",
                                  .is_patch = false});
    return rewritten;
}

} // namespace alfs::parser::book_artifact_helpers
