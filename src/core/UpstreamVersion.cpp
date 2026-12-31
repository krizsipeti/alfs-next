#include "alfs/core/UpstreamVersion.hpp"

#include "alfs/core/AsciiText.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Longest version accepted by is_valid_upstream_version().
constexpr std::size_t kMaxVersionLength = 64;

/// @brief Source archive suffixes, in the order source_archive_rank() prefers them.
///
/// @details This is the one canonical list: is_safe_source_filename() refuses a name
/// that is only one of these endings, and the recipe check and the executor both use
/// that predicate, so they cannot disagree about a bare suffix.
constexpr std::array<std::string_view, 11> kArchiveSuffixes = {
    ".tar.xz", ".tar.zst", ".tar.bz2", ".tar.lz", ".tar.lzma", ".txz",
    ".tbz2",   ".tar.gz",  ".tgz",     ".zip",    ".tar"};

/// @brief Prefixes of release tags skipped before the version.
constexpr std::array<std::string_view, 8> kTagPrefixes = {
    "release-", "release_", "version-", "version_", "rel-", "rel_", "ver-", "ver_"};

/// @brief One run of digits or letters of a version.
struct VersionToken
{
    /// @brief Digits without leading zeros (`0` for zeros only), or letters in lower case.
    std::string text;
    /// @brief True for a run of digits.
    bool numeric = false;
};

/// @brief Tells whether a character is ASCII white space, whatever the locale.
/// @param ch Character.
/// @return True for space, tab, newline, carriage return, vertical tab, and form feed.
/// @throws None.
bool is_ascii_space(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

/// @brief Tells whether a text starts with a prefix, without regard to case.
/// @param text Text to inspect.
/// @param prefix Expected start.
/// @return True when @p text starts with @p prefix.
/// @throws None.
bool starts_with_nocase(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() &&
           std::ranges::equal(text.substr(0, prefix.size()), prefix, [](char left, char right)
                              { return ascii_lower_char(left) == ascii_lower_char(right); });
}

/// @brief Tells whether a text ends with a suffix, without regard to case.
/// @param text Text to inspect.
/// @param suffix Expected end.
/// @return True when @p text ends with @p suffix.
/// @throws None.
bool ends_with_nocase(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() &&
           std::ranges::equal(text.substr(text.size() - suffix.size()), suffix,
                              [](char left, char right)
                              { return ascii_lower_char(left) == ascii_lower_char(right); });
}

/// @brief Splits a version into runs of digits and runs of letters.
/// @param version Version text.
/// @return The runs in order; separators are dropped.
/// @throws std::bad_alloc If memory runs out.
std::vector<VersionToken> version_tokens(std::string_view version)
{
    std::vector<VersionToken> tokens;
    std::size_t index = 0;
    while (index < version.size())
    {
        const char ch = version[index];
        if (!is_ascii_digit(ch) && !is_ascii_alpha(ch))
        {
            ++index;
            continue;
        }
        const bool numeric = is_ascii_digit(ch);
        VersionToken token;
        token.numeric = numeric;
        while (index < version.size() &&
               (numeric ? is_ascii_digit(version[index]) : is_ascii_alpha(version[index])))
        {
            token.text.push_back(ascii_lower_char(version[index]));
            ++index;
        }
        if (numeric)
        {
            const std::size_t first = token.text.find_first_not_of('0');
            token.text = first == std::string::npos ? "0" : token.text.substr(first);
        }
        tokens.push_back(std::move(token));
    }
    return tokens;
}

/// @brief Ranks a pre-release word; higher ranks are closer to the release.
/// @param tokens Runs of a version.
/// @param index Run to inspect.
/// @return 0 to 4 for a pre-release word (`dev`/`snapshot`/`nightly`, `alpha`/`a`,
///         `beta`/`b`, `pre`/`preview`, `rc`), or -1 when the run is no such word.
/// @throws None.
int prerelease_rank(const std::vector<VersionToken> &tokens, std::size_t index)
{
    const VersionToken &token = tokens.at(index);
    if (token.numeric)
        return -1;
    const std::string &word = token.text;
    if (word == "dev" || word == "snapshot" || word == "nightly")
        return 0;
    if (word == "alpha")
        return 1;
    if (word == "beta")
        return 2;
    if (word == "pre" || word == "preview")
        return 3;
    if (word == "rc")
        return 4;
    // `a1`/`b2` are pre-releases (Python's style); a trailing `a` (`1.0.2a`) is not.
    const bool number_follows = index + 1 < tokens.size() && tokens.at(index + 1).numeric;
    if (word == "a" && number_follows)
        return 1;
    if (word == "b" && number_follows)
        return 2;
    return -1;
}

/// @brief Compares two runs at the same place of two versions.
/// @param left_tokens Runs of the first version.
/// @param right_tokens Runs of the second version.
/// @param index Place of both runs.
/// @return Negative, zero, or positive like compare_versions().
/// @throws None.
int compare_tokens(const std::vector<VersionToken> &left_tokens,
                   const std::vector<VersionToken> &right_tokens, std::size_t index)
{
    const VersionToken &left = left_tokens.at(index);
    const VersionToken &right = right_tokens.at(index);
    if (left.numeric != right.numeric)
        return left.numeric ? 1 : -1;
    if (left.numeric)
    {
        if (left.text.size() != right.text.size())
            return left.text.size() < right.text.size() ? -1 : 1;
        return left.text.compare(right.text);
    }
    const int left_rank = prerelease_rank(left_tokens, index);
    const int right_rank = prerelease_rank(right_tokens, index);
    if (left_rank >= 0 && right_rank >= 0 && left_rank != right_rank)
        return left_rank < right_rank ? -1 : 1;
    return left.text.compare(right.text);
}

/// @brief Strips a package name and a separator from the start of a text.
/// @param text Tag or file stem.
/// @param names Candidate package names.
/// @return The rest after `<name>-` or `<name>_`, or @p text when no name fits.
/// @throws None.
std::string_view strip_package_name(std::string_view text, const std::vector<std::string> &names)
{
    for (const std::string &name : names)
    {
        if (name.empty() || text.size() <= name.size() + 1 || !starts_with_nocase(text, name))
            continue;
        const char separator = text[name.size()];
        if (separator == '-' || separator == '_')
            return text.substr(name.size() + 1);
    }
    return text;
}

/// @brief Strips a `v` or `V` that comes right before a digit.
/// @param text Version candidate.
/// @return @p text without that letter.
/// @throws None.
std::string_view strip_v(std::string_view text)
{
    if (text.size() > 1 && (text.front() == 'v' || text.front() == 'V') && is_ascii_digit(text[1]))
        return text.substr(1);
    return text;
}
} // namespace

bool is_valid_upstream_version(std::string_view version)
{
    if (version.empty() || version.size() > kMaxVersionLength)
        return false;
    if (!is_ascii_digit(version.front()) && !is_ascii_alpha(version.front()))
        return false;
    return std::ranges::all_of(version,
                               [](char ch)
                               {
                                   return is_ascii_digit(ch) || is_ascii_alpha(ch) || ch == '.' ||
                                          ch == '_' || ch == '+' || ch == '~' || ch == '-';
                               });
}

int compare_versions(std::string_view left, std::string_view right)
{
    const std::vector<VersionToken> left_tokens = version_tokens(left);
    const std::vector<VersionToken> right_tokens = version_tokens(right);
    const std::size_t common = std::min(left_tokens.size(), right_tokens.size());
    for (std::size_t index = 0; index < common; ++index)
    {
        if (const int order = compare_tokens(left_tokens, right_tokens, index); order != 0)
            return order;
    }
    if (left_tokens.size() == right_tokens.size())
        return 0;
    // One version continues the other: `1.0.1` is newer than `1.0`, `1.0rc1` older.
    const bool left_longer = left_tokens.size() > right_tokens.size();
    const std::vector<VersionToken> &longer = left_longer ? left_tokens : right_tokens;
    const bool longer_is_newer = prerelease_rank(longer, common) < 0;
    return longer_is_newer == left_longer ? 1 : -1;
}

bool is_prerelease_version(std::string_view version)
{
    const std::vector<VersionToken> tokens = version_tokens(version);
    for (std::size_t index = 0; index < tokens.size(); ++index)
    {
        if (prerelease_rank(tokens, index) >= 0)
            return true;
    }
    return false;
}

bool version_in_series(std::string_view version, std::string_view series)
{
    const std::vector<VersionToken> series_tokens = version_tokens(series);
    const std::vector<VersionToken> version_tokens_list = version_tokens(version);
    if (series_tokens.size() > version_tokens_list.size())
        return false;
    for (std::size_t index = 0; index < series_tokens.size(); ++index)
    {
        const VersionToken &expected = series_tokens.at(index);
        const VersionToken &actual = version_tokens_list.at(index);
        if (!expected.numeric || !actual.numeric || expected.text != actual.text)
            return false;
    }
    return true;
}

std::optional<std::string> version_from_tag(std::string_view tag,
                                            const std::vector<std::string> &names)
{
    std::string_view rest = strip_package_name(tag, names);
    for (const std::string_view prefix : kTagPrefixes)
    {
        if (starts_with_nocase(rest, prefix))
        {
            rest.remove_prefix(prefix.size());
            break;
        }
    }
    rest = strip_v(rest);
    if (rest.empty() || !is_ascii_digit(rest.front()))
        return std::nullopt;
    std::string version(rest);
    if (version.find('.') == std::string::npos)
        std::ranges::replace(version, '_', '.');
    if (!is_valid_upstream_version(version))
        return std::nullopt;
    return version;
}

std::optional<std::string> version_from_filename(std::string_view filename,
                                                 const std::vector<std::string> &names)
{
    const std::string_view suffix = source_archive_suffix(filename);
    if (suffix.empty())
        return std::nullopt;
    const std::string_view stem = filename.substr(0, filename.size() - suffix.size());
    const std::string_view after_name = strip_package_name(stem, names);
    if (after_name.size() == stem.size())
        return std::nullopt;
    const std::string_view rest = strip_v(after_name);
    if (rest.empty() || !is_ascii_digit(rest.front()) || !is_valid_upstream_version(rest))
        return std::nullopt;
    return std::string(rest);
}

std::string_view source_archive_suffix(std::string_view filename)
{
    for (const std::string_view suffix : kArchiveSuffixes)
    {
        if (filename.size() > suffix.size() && ends_with_nocase(filename, suffix))
            return filename.substr(filename.size() - suffix.size());
    }
    return {};
}

std::string_view versionless_name(std::string_view name)
{
    std::size_t end = name.size();
    for (std::size_t index = 1; index + 1 < name.size(); ++index)
    {
        if ((name[index] == '-' || name[index] == '_') && is_ascii_digit(name[index + 1]))
        {
            end = index;
            break;
        }
    }
    name = name.substr(0, end);
    while (!name.empty() && is_ascii_space(name.front()))
        name.remove_prefix(1);
    while (!name.empty() && is_ascii_space(name.back()))
        name.remove_suffix(1);
    return name;
}

int source_archive_rank(std::string_view suffix)
{
    for (std::size_t index = 0; index < kArchiveSuffixes.size(); ++index)
    {
        if (suffix.size() == kArchiveSuffixes.at(index).size() &&
            ends_with_nocase(suffix, kArchiveSuffixes.at(index)))
            return static_cast<int>(index);
    }
    return static_cast<int>(kArchiveSuffixes.size()) + 1;
}

bool is_bare_archive_suffix(std::string_view filename)
{
    return !filename.empty() &&
           source_archive_rank(filename) < static_cast<int>(kArchiveSuffixes.size());
}

bool is_safe_source_filename(std::string_view filename)
{
    return !filename.empty() && filename != "." && filename.find("..") == std::string_view::npos &&
           filename.find('/') == std::string_view::npos &&
           filename.find('\\') == std::string_view::npos &&
           filename.find('\0') == std::string_view::npos && !is_bare_archive_suffix(filename);
}

std::optional<std::string> version_from_pattern(std::string_view text, std::string_view pattern)
{
    const std::regex expression{std::string(pattern), std::regex::ECMAScript};
    const std::string subject(text);
    std::smatch match;
    if (!std::regex_match(subject, match, expression) || match.size() < 2 || !match[1].matched ||
        match[1].length() == 0)
        return std::nullopt;
    return match[1].str();
}

std::string version_pattern_problem(std::string_view pattern)
{
    try
    {
        const std::regex expression{std::string(pattern), std::regex::ECMAScript};
        if (expression.mark_count() < 1)
            return "it needs a capture group around the version, such as 'v(.+)'";
        return {};
    }
    catch (const std::regex_error &error)
    {
        return std::string("it is not a valid regular expression (") + error.what() + ")";
    }
}

} // namespace alfs::core
