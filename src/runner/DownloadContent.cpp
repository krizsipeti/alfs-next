#include "alfs/runner/DownloadContent.hpp"

#include "alfs/runner/ArchiveIO.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>

namespace alfs::runner
{
namespace
{
/// @brief Bytes read from the start of a download for the content checks.
constexpr std::size_t kHeadBytes = 512;

/// @brief Offset of the `ustar` magic in a POSIX tar header.
constexpr std::size_t kTarMagicOffset = 257;

/// @brief Compares the start of a text with a lowercase prefix, ignoring case.
///
/// @param text Text to inspect.
/// @param lowercase_prefix Prefix written in lowercase.
/// @return True when the text starts with the prefix in any case.
/// @throws None.
bool starts_with_ignoring_case(std::string_view text, std::string_view lowercase_prefix)
{
    if (text.size() < lowercase_prefix.size())
        return false;
    for (std::size_t index = 0; index < lowercase_prefix.size(); ++index)
    {
        const auto character = static_cast<unsigned char>(text[index]);
        if (std::tolower(character) != lowercase_prefix[index])
            return false;
    }
    return true;
}

/// @brief Compares the end of a text with a lowercase suffix, ignoring case.
///
/// @param text Text to inspect.
/// @param lowercase_suffix Suffix written in lowercase.
/// @return True when the text ends with the suffix in any case.
/// @throws None.
bool ends_with_ignoring_case(std::string_view text, std::string_view lowercase_suffix)
{
    if (text.size() < lowercase_suffix.size())
        return false;
    return starts_with_ignoring_case(text.substr(text.size() - lowercase_suffix.size()),
                                     lowercase_suffix);
}

/// @brief Tells whether a text starts with one of some names that ends right there.
///
/// @param text Text to inspect.
/// @param lowercase_names Candidate names in lowercase; case is ignored in the text.
/// @param delimiters Characters (besides white space) that may follow a name.
/// @return True when a name is followed by the end, white space, or a delimiter.
/// @throws None.
bool starts_with_name(std::string_view text,
                      std::initializer_list<std::string_view> lowercase_names,
                      std::string_view delimiters)
{
    return std::ranges::any_of(
        lowercase_names,
        [text, delimiters](std::string_view name)
        {
            if (!starts_with_ignoring_case(text, name))
                return false;
            const std::string_view after = text.substr(name.size());
            return after.empty() || delimiters.find(after.front()) != std::string_view::npos ||
                   std::isspace(static_cast<unsigned char>(after.front())) != 0;
        });
}

/// @brief Drops the white space at the start of a text.
///
/// @param text Text to trim.
/// @return The text from its first non-space character.
/// @throws None.
std::string_view skip_space(std::string_view text)
{
    std::size_t first = 0;
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first])) != 0)
        ++first;
    return text.substr(first);
}

/// @brief Drops one leading construct that ends with a closing marker.
///
/// @param text Text that may start with the construct.
/// @param opening Opening marker, such as `<!--`.
/// @param closing Closing marker, such as `-->`.
/// @param[out] rest The text after the construct when one was dropped.
/// @return True when the text started with the opening marker (even unterminated).
/// @throws None.
bool skip_construct(std::string_view text, std::string_view opening, std::string_view closing,
                    std::string_view &rest)
{
    if (!text.starts_with(opening))
        return false;
    const std::size_t end = text.find(closing, opening.size());
    rest = end == std::string_view::npos ? std::string_view{} : text.substr(end + closing.size());
    return true;
}

/// @brief Tells whether a text starts with the HTML doctype, `<!doctype html`.
///
/// @details Case is ignored, and one or more white space characters (spaces,
/// tabs, line breaks) must separate the two words: `<!DOCTYPE  html>` and
/// `<!DOCTYPE\nhtml>` count, `<!DOCTYPEhtml>` does not.
///
/// @param text Text to inspect.
/// @return True when `<!doctype`, white space, and the name `html` (ended by
///         `>`, `/`, white space, or the end of the text) start the text.
/// @throws None.
bool starts_with_html_doctype(std::string_view text)
{
    constexpr std::string_view kKeyword = "<!doctype";
    if (!starts_with_ignoring_case(text, kKeyword))
        return false;
    const std::string_view after_keyword = text.substr(kKeyword.size());
    const std::string_view name = skip_space(after_keyword);
    return name.size() < after_keyword.size() && starts_with_name(name, {"html"}, ">/");
}

/// @brief Reads up to kHeadBytes from the start of a file.
///
/// @param path File to read.
/// @return The bytes read (fewer for a short file).
/// @throws std::runtime_error If the file cannot be opened or read.
std::string read_head(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to inspect downloaded file " + path.string() + ".");
    std::array<char, kHeadBytes> bytes{};
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (input.bad())
        throw std::runtime_error("Unable to read downloaded file " + path.string() + ".");
    return {bytes.data(), static_cast<std::size_t>(input.gcount())};
}
} // namespace

bool has_archive_signature(std::string_view head)
{
    using namespace std::string_view_literals;
    static constexpr std::array<std::string_view, 6> kMagics = {
        "\xFD\x37\x7A\x58\x5A\x00"sv, "\x1F\x8B"sv, "BZh"sv,
        "\x28\xB5\x2F\xFD"sv,         "LZIP"sv,     "PK\x03\x04"sv};
    if (std::ranges::any_of(kMagics,
                            [head](std::string_view magic) { return head.starts_with(magic); }))
        return true;
    return head.size() >= kTarMagicOffset + 5 && head.substr(kTarMagicOffset, 5) == "ustar";
}

bool looks_like_html(std::string_view head)
{
    std::string_view text = head;
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    while (true)
    {
        text = skip_space(text);
        std::string_view rest;
        if (!skip_construct(text, "<?", "?>", rest) && !skip_construct(text, "<!--", "-->", rest))
            break;
        text = rest;
    }
    // The tag name must end there: `<html>`, `<html lang=...>`, but not `<htmlfoo`.
    return starts_with_html_doctype(text) ||
           starts_with_name(text, {"<html", "<head", "<body"}, ">/");
}

bool is_html_content_type(std::string_view content_type)
{
    return starts_with_name(skip_space(content_type), {"text/html", "application/xhtml+xml"}, ";");
}

DownloadContentCheck check_downloaded_content(const std::filesystem::path &path,
                                              std::string_view filename,
                                              std::string_view content_type)
{
    const std::string head = read_head(path);
    if (is_archive_filename(filename))
    {
        if (has_archive_signature(head))
            return {};
        if (looks_like_html(head) || is_html_content_type(content_type))
            return {.verdict = DownloadContentVerdict::Html,
                    .reason =
                        "server returned an HTML challenge or landing page instead of an archive"};
        return {.verdict = DownloadContentVerdict::NotArchive,
                .reason = "the download is not an archive (no xz, gzip, bzip2, zstd, lzip, zip, or "
                          "tar signature)"};
    }
    if (ends_with_ignoring_case(filename, ".html") || ends_with_ignoring_case(filename, ".htm"))
        return {};
    if (is_html_content_type(content_type))
        return {.verdict = DownloadContentVerdict::Html,
                .reason =
                    "server sent an HTML page (Content-Type " + std::string(content_type) + ")"};
    if (looks_like_html(head))
        return {.verdict = DownloadContentVerdict::Html,
                .reason = "server sent an HTML page instead of the file"};
    return {};
}
} // namespace alfs::runner
