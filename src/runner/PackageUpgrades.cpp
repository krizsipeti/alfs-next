#include "alfs/runner/PackageUpgrades.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace alfs::runner
{

namespace
{
/// @brief One digit run or letter run of a version string.
struct VersionToken
{
    /// @brief True for a digit run.
    bool numeric = false;
    /// @brief Token text; digit runs have their leading zeros removed.
    std::string text;
};

/// @brief Splits a version string into digit and letter runs.
///
/// @param version Version text such as `1.2.3rc1`.
/// @return Tokens in order; separators are dropped and letters are lowercased.
/// @throws None.
std::vector<VersionToken> tokenize_version(std::string_view version)
{
    std::vector<VersionToken> tokens;
    std::size_t index = 0;
    while (index < version.size())
    {
        const auto character = static_cast<unsigned char>(version[index]);
        if (std::isalnum(character) == 0)
        {
            ++index;
            continue;
        }
        const bool numeric = std::isdigit(character) != 0;
        VersionToken token{.numeric = numeric, .text = {}};
        while (index < version.size())
        {
            const auto next = static_cast<unsigned char>(version[index]);
            if ((std::isdigit(next) != 0) != numeric || std::isalnum(next) == 0)
            {
                break;
            }
            token.text.push_back(static_cast<char>(std::tolower(next)));
            ++index;
        }
        if (numeric)
        {
            const std::size_t first_digit = token.text.find_first_not_of('0');
            token.text = first_digit == std::string::npos ? "0" : token.text.substr(first_digit);
        }
        tokens.push_back(std::move(token));
    }
    return tokens;
}

/// @brief Orders two tokens found at the same position.
///
/// @param left Token of the first version.
/// @param right Token of the second version.
/// @return Negative, zero, or positive like `compare_package_versions`.
/// @throws None.
int compare_tokens(const VersionToken &left, const VersionToken &right)
{
    if (left.numeric != right.numeric)
    {
        return left.numeric ? 1 : -1;
    }
    if (left.numeric && left.text.size() != right.text.size())
    {
        return left.text.size() < right.text.size() ? -1 : 1;
    }
    const int order = left.text.compare(right.text);
    return (order > 0 ? 1 : 0) - (order < 0 ? 1 : 0);
}

/// @brief Tells whether a letter run marks a pre-release (`1.0rc1` before `1.0`).
///
/// @param token Token that follows the end of the shorter version.
/// @return True for `alpha`, `beta`, `pre`, and `rc`.
/// @throws None.
bool is_prerelease_token(const VersionToken &token)
{
    constexpr std::array<std::string_view, 4> kPrereleaseWords = {"alpha", "beta", "pre", "rc"};
    return !token.numeric &&
           std::ranges::find(kPrereleaseWords, token.text) != kPrereleaseWords.end();
}
} // namespace

int compare_package_versions(std::string_view left, std::string_view right)
{
    const std::vector<VersionToken> left_tokens = tokenize_version(left);
    const std::vector<VersionToken> right_tokens = tokenize_version(right);
    const std::size_t common = std::min(left_tokens.size(), right_tokens.size());
    for (std::size_t index = 0; index < common; ++index)
    {
        if (const int order = compare_tokens(left_tokens[index], right_tokens[index]); order != 0)
        {
            return order;
        }
    }
    const bool left_longer = left_tokens.size() > right_tokens.size();
    const std::vector<VersionToken> &longer = left_longer ? left_tokens : right_tokens;
    const auto extra =
        std::find_if(longer.begin() + static_cast<std::ptrdiff_t>(common), longer.end(),
                     [](const VersionToken &token) { return !token.numeric || token.text != "0"; });
    if (extra == longer.end())
    {
        return 0;
    }
    const int longer_is_newer = is_prerelease_token(*extra) ? -1 : 1;
    return left_longer ? longer_is_newer : -longer_is_newer;
}

std::vector<PackageUpgrade> find_package_upgrades(const InstalledDatabase &database,
                                                  const std::vector<core::PackageNode> &book_nodes,
                                                  const std::set<std::string> &limit_to)
{
    std::map<std::string, const core::PackageNode *> nodes_by_id;
    for (const core::PackageNode &node : book_nodes)
    {
        nodes_by_id.emplace(node.node_id, &node);
    }
    std::vector<PackageUpgrade> upgrades;
    for (const auto &[node_id, record] : database.packages)
    {
        if (!limit_to.empty() && !limit_to.contains(node_id))
        {
            continue;
        }
        const auto book_node = nodes_by_id.find(node_id);
        if (book_node == nodes_by_id.end() || record.version.empty())
        {
            continue;
        }
        std::string book_version = infer_node_version(*book_node->second);
        if (book_version.empty() || compare_package_versions(record.version, book_version) >= 0)
        {
            continue;
        }
        upgrades.push_back({.node_id = node_id,
                            .name = book_node->second->name,
                            .installed_version = record.version,
                            .book_version = std::move(book_version)});
    }
    return upgrades;
}

} // namespace alfs::runner
