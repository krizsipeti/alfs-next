#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fnmatch.h>

#include "BookLoaderDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;

namespace
{
using book_artifact_helpers::trim_text;
using docbook_xml::collect_text_recursive;
using docbook_xml::is_in_admonition;
using docbook_xml::matches_revision;
} // namespace
using namespace detail;

namespace
{
/// @brief Tells whether a URL links a web page (`.html`, `.htm`, `.php`, ignoring the query
/// and case) rather than a download.
/// @param url Link target.
/// @return True for a link to a page.
/// @throws std::bad_alloc If the URL cannot be copied.
bool is_book_page_link(const std::string &url)
{
    std::string lowered = url;
    if (const std::size_t query = lowered.find_first_of("?#"); query != std::string::npos)
        lowered.resize(query);
    std::ranges::transform(lowered, lowered.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    return lowered.ends_with(".html") || lowered.ends_with(".htm") || lowered.ends_with(".php");
}

/// @brief Takes the SHA-256 sum, or else the MD5 sum, that a text gives for an artifact.
/// @param text Text that may hold "SHA256 sum: ..." or "MD5 sum: ...".
/// @param artifact Receives the algorithm and the checksum.
/// @return Whether a checksum was found.
/// @throws std::regex_error If a checksum expression cannot be compiled.
bool attach_checksum(std::string_view text, SourceArtifact &artifact)
{
    static const std::regex sha256_expression(R"(SHA256\s+sum:\s*([a-fA-F0-9]{64}))",
                                              std::regex::icase);
    static const std::regex md5_expression(R"(MD5\s+sum:\s*([a-fA-F0-9]{32}))", std::regex::icase);
    const std::string owned_text(text);
    std::smatch match;
    if (std::regex_search(owned_text, match, sha256_expression))
    {
        artifact.hash_algo = "sha256";
        artifact.checksum = match[1].str();
        return true;
    }
    if (std::regex_search(owned_text, match, md5_expression))
    {
        artifact.hash_algo = "md5";
        artifact.checksum = match[1].str();
        return true;
    }
    return false;
}

/// @brief Looks for an artifact's checksum in the other active paragraphs of its list item.
/// @param download_item List item of the download.
/// @param para Paragraph with the download link, which was searched already.
/// @param pkg_sect Package section, whose admonitions are skipped.
/// @param init_system Init-system revision used to filter XML content.
/// @param artifact Receives the checksum.
/// @return Whether a checksum was found.
/// @throws std::regex_error If a checksum expression cannot be compiled.
bool attach_sibling_para_checksum(const pugi::xml_node &download_item, const pugi::xml_node &para,
                                  const pugi::xml_node &pkg_sect, std::string_view init_system,
                                  SourceArtifact &artifact)
{
    for (const pugi::xml_node sibling_para : download_item.children("para"))
    {
        if (sibling_para == para || !matches_revision(sibling_para, init_system) ||
            is_in_admonition(sibling_para, pkg_sect))
        {
            continue;
        }
        std::string sibling_para_text;
        collect_text_recursive(sibling_para, init_system, sibling_para_text, true);
        if (attach_checksum(sibling_para_text, artifact))
        {
            return true;
        }
    }
    return false;
}

/// @brief Tells whether a list item holds an active download link of its own.
/// @param sibling List item.
/// @param pkg_sect Package section, whose admonitions are skipped.
/// @param init_system Init-system revision used to filter XML content.
/// @return True when a link's URL is neither empty nor ends in `/`.
/// @throws std::bad_alloc If a URL cannot be copied.
bool has_download_link(const pugi::xml_node &sibling, const pugi::xml_node &pkg_sect,
                       std::string_view init_system)
{
    bool contains_download_link = false;
    for (const pugi::xpath_node sibling_link_match : sibling.select_nodes(".//ulink"))
    {
        const pugi::xml_node sibling_link = sibling_link_match.node();
        if (!matches_revision(sibling_link, init_system) ||
            is_in_admonition(sibling_link, pkg_sect))
        {
            continue;
        }
        const std::string sibling_url = trim_text(sibling_link.attribute("url").as_string());
        if (!sibling_url.empty() && !sibling_url.ends_with('/'))
        {
            contains_download_link = true;
            break;
        }
    }
    return contains_download_link;
}

/// @brief Looks for an artifact's checksum in the active list items after its own, up to the
/// next item with a download link of its own.
/// @param download_item List item of the download.
/// @param pkg_sect Package section, whose admonitions are skipped.
/// @param init_system Init-system revision used to filter XML content.
/// @param artifact Receives the checksum.
/// @throws std::regex_error If a checksum expression cannot be compiled.
void attach_following_item_checksum(const pugi::xml_node &download_item,
                                    const pugi::xml_node &pkg_sect, std::string_view init_system,
                                    SourceArtifact &artifact)
{
    const pugi::xml_node itemizedlist = download_item.parent();
    bool passed_download_item = false;
    for (const pugi::xml_node sibling : itemizedlist.children("listitem"))
    {
        if (sibling == download_item)
        {
            passed_download_item = true;
            continue;
        }
        if (!passed_download_item || !matches_revision(sibling, init_system) ||
            is_in_admonition(sibling, pkg_sect))
        {
            continue;
        }

        if (has_download_link(sibling, pkg_sect, init_system))
        {
            break;
        }

        std::string sibling_text;
        collect_text_recursive(sibling, init_system, sibling_text, true);
        if (attach_checksum(sibling_text, artifact))
        {
            break;
        }
    }
}
} // namespace

namespace detail
{
std::vector<SourceArtifact> extract_artifacts(const pugi::xml_node &pkg_sect,
                                              std::string_view init_system)
{
    std::vector<SourceArtifact> artifacts;
    for (const pugi::xpath_node item_match : pkg_sect.select_nodes(".//itemizedlist/listitem"))
    {
        const pugi::xml_node download_item = item_match.node();
        if (!matches_revision(download_item, init_system) ||
            is_in_admonition(download_item, pkg_sect))
        {
            continue;
        }

        for (const pugi::xpath_node para_match : download_item.select_nodes("./para"))
        {
            const pugi::xml_node para = para_match.node();
            if (!matches_revision(para, init_system) || is_in_admonition(para, pkg_sect))
            {
                continue;
            }

            const pugi::xml_node ulink = para.child("ulink");
            if (!ulink || !matches_revision(ulink, init_system) ||
                is_in_admonition(ulink, pkg_sect))
            {
                continue;
            }

            SourceArtifact artifact;
            artifact.url = trim_text(ulink.attribute("url").as_string());
            if (artifact.url.empty() || artifact.url.ends_with('/'))
            {
                continue;
            }
            // Links to other book pages (e.g. GLFS' "BLFS Equivalent
            // Packages" list) are references, not downloads.
            if (is_book_page_link(artifact.url))
                continue;

            if (const std::size_t slash = artifact.url.find_last_of('/');
                slash != std::string::npos)
            {
                artifact.filename = artifact.url.substr(slash + 1);
            }
            artifact.is_patch = artifact.filename.find(".patch") != std::string::npos;

            std::string full_para;
            collect_text_recursive(para, init_system, full_para, true);
            bool checksum_found = attach_checksum(full_para, artifact);
            if (!checksum_found)
                checksum_found = attach_sibling_para_checksum(download_item, para, pkg_sect,
                                                              init_system, artifact);
            if (!checksum_found)
                attach_following_item_checksum(download_item, pkg_sect, init_system, artifact);

            artifacts.push_back(std::move(artifact));
        }
    }
    return artifacts;
}
} // namespace detail

namespace
{
/// @brief Parses an SBU quantity, using the upper bound for ranges.
///
/// @param text Text containing an SBU value.
/// @return Parsed SBU quantity, or no value when no valid SBU figure exists.
/// @throws None.
std::optional<double> parse_sbu_value(std::string_view text)
{
    static const std::regex sbu_expression(
        R"((?:less\s+than|about|approx(?:imately)?\.?|approximately)?\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+)(?:\s*(?:-|to)\s*([0-9]+(?:\.[0-9]+)?|\.[0-9]+))?\s*SBU)",
        std::regex::icase);
    // The expression needs a literal "SBU" (any case); skip the regex otherwise.
    // One object for both ends: two "SBU" literals need not be the same array.
    constexpr std::string_view kSbu = "SBU";
    const auto sbu =
        std::ranges::search(text, kSbu, [](char left, char right)
                            { return std::toupper(static_cast<unsigned char>(left)) == right; });
    if (sbu.empty())
    {
        return std::nullopt;
    }
    const std::string owned_text(text);
    std::smatch match;
    if (!std::regex_search(owned_text, match, sbu_expression))
    {
        return std::nullopt;
    }

    const std::string &selected_bound = match[2].matched ? match[2].str() : match[1].str();
    double value = 0.0;
    const char *begin = selected_bound.data();
    const char *end = begin + selected_bound.size();
    const auto result = std::from_chars(begin, end, value, std::chars_format::general);
    if (result.ec != std::errc{} || result.ptr != end)
    {
        return std::nullopt;
    }
    return value;
}

/// @brief Lower-cases ASCII letters.
/// @param text Text.
/// @return Lower-case copy.
/// @throws None.
std::string lowercase(std::string text)
{
    std::ranges::transform(text, text.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    return text;
}

/// @brief Reads the active text of an element, with its white space trimmed.
/// @param element Element.
/// @param init_system Active init-system revision.
/// @return Trimmed text.
/// @throws std::bad_alloc If the text cannot be allocated.
std::string read_text(const pugi::xml_node &element, std::string_view init_system)
{
    std::string text;
    collect_text_recursive(element, init_system, text, true);
    return trim_text(text);
}

/// @brief Reads the texts of a table row's active cells.
/// @param row Table row (`row` or `tr`).
/// @param package_info Section whose admonitions are skipped.
/// @param init_system Active init-system revision.
/// @return Trimmed cell texts in row order.
/// @throws std::bad_alloc If the texts cannot be allocated.
std::vector<std::string> active_cell_texts(const pugi::xml_node &row,
                                           const pugi::xml_node &package_info,
                                           std::string_view init_system)
{
    std::vector<std::string> cells;
    for (const pugi::xpath_node cell_match : row.select_nodes("./entry | ./td | ./th"))
    {
        const pugi::xml_node cell = cell_match.node();
        if (matches_revision(cell, init_system) && !is_in_admonition(cell, package_info))
        {
            cells.push_back(read_text(cell, init_system));
        }
    }
    return cells;
}

/// @brief Reads an SBU estimate from the build time column of a segmented list.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The estimate of the first active item whose build time segment has one.
/// @throws None.
std::optional<double> sbu_from_segmented_lists(const pugi::xml_node &package_info,
                                               std::string_view init_system)
{
    for (const pugi::xpath_node list_match : package_info.select_nodes(".//segmentedlist"))
    {
        const pugi::xml_node list = list_match.node();
        if (!matches_revision(list, init_system) || is_in_admonition(list, package_info))
        {
            continue;
        }

        std::size_t estimated_index = 0;
        bool found_estimated_title = false;
        for (const pugi::xml_node title : list.children("segtitle"))
        {
            const std::string title_text = lowercase(read_text(title, init_system));
            if (title_text.find("estimated build time") != std::string::npos ||
                title_text.find("build time") != std::string::npos)
            {
                found_estimated_title = true;
                break;
            }
            ++estimated_index;
        }
        if (!found_estimated_title)
        {
            continue;
        }

        for (const pugi::xml_node item : list.children("seglistitem"))
        {
            if (!matches_revision(item, init_system) || is_in_admonition(item, package_info))
            {
                continue;
            }
            std::size_t segment_index = 0;
            for (const pugi::xml_node segment : item.children("seg"))
            {
                if (segment_index++ != estimated_index)
                {
                    continue;
                }
                if (const auto estimate = parse_sbu_value(read_text(segment, init_system)))
                {
                    return estimate;
                }
                break;
            }
        }
    }
    return std::nullopt;
}

/// @brief Reads an SBU estimate from a table: any cell of a row with a build time label, or
/// the labeled column of a later row.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The first estimate found.
/// @throws None.
std::optional<double> sbu_from_tables(const pugi::xml_node &package_info,
                                      std::string_view init_system)
{
    for (const pugi::xpath_node table_match :
         package_info.select_nodes(".//table | .//informaltable"))
    {
        const pugi::xml_node table = table_match.node();
        if (!matches_revision(table, init_system) || is_in_admonition(table, package_info))
        {
            continue;
        }

        std::optional<std::size_t> estimated_column;
        for (const pugi::xpath_node row_match : table.select_nodes(".//row | .//tr"))
        {
            const pugi::xml_node row = row_match.node();
            if (!matches_revision(row, init_system) || is_in_admonition(row, package_info))
            {
                continue;
            }

            const std::vector<std::string> cells =
                active_cell_texts(row, package_info, init_system);

            bool found_estimated_label = false;
            for (std::size_t index = 0; index < cells.size(); ++index)
            {
                const std::string cell_text = lowercase(cells[index]);
                if (cell_text.find("estimated build time") != std::string::npos ||
                    cell_text.find("build time") != std::string::npos)
                {
                    found_estimated_label = true;
                    estimated_column = index;
                    break;
                }
            }
            if (found_estimated_label)
            {
                for (const std::string &cell : cells)
                {
                    if (const auto estimate = parse_sbu_value(cell))
                    {
                        return estimate;
                    }
                }
            }
            else if (estimated_column && *estimated_column < cells.size())
            {
                if (const auto estimate = parse_sbu_value(cells[*estimated_column]))
                {
                    return estimate;
                }
            }
        }
    }
    return std::nullopt;
}

/// @brief Reads an SBU estimate from prose: the first active paragraph that mentions an
/// estimate or the build time, else the first active paragraph with an SBU figure.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The estimate found.
/// @throws None.
std::optional<double> sbu_from_paragraphs(const pugi::xml_node &package_info,
                                          std::string_view init_system)
{
    const auto paragraphs = package_info.select_nodes(".//para");
    for (const pugi::xpath_node paragraph_match : paragraphs)
    {
        const pugi::xml_node paragraph = paragraph_match.node();
        if (!matches_revision(paragraph, init_system) || is_in_admonition(paragraph, package_info))
        {
            continue;
        }
        const std::string paragraph_text = read_text(paragraph, init_system);
        const std::string normalized_text = lowercase(paragraph_text);
        const auto estimate = parse_sbu_value(paragraph_text);
        if (!estimate)
        {
            continue;
        }
        if (normalized_text.find("estimated") != std::string::npos ||
            normalized_text.find("build time") != std::string::npos)
        {
            return estimate;
        }
    }
    for (const pugi::xpath_node paragraph_match : paragraphs)
    {
        const pugi::xml_node paragraph = paragraph_match.node();
        if (!matches_revision(paragraph, init_system) || is_in_admonition(paragraph, package_info))
        {
            continue;
        }
        if (const auto estimate = parse_sbu_value(read_text(paragraph, init_system)))
        {
            return estimate;
        }
    }
    return std::nullopt;
}
} // namespace

namespace detail
{
double extract_estimated_sbu(const pugi::xml_node &package_info, std::string_view init_system)
{
    if (const auto estimate = sbu_from_segmented_lists(package_info, init_system))
        return *estimate;
    if (const auto estimate = sbu_from_tables(package_info, init_system))
        return *estimate;
    if (const auto estimate = sbu_from_paragraphs(package_info, init_system))
        return *estimate;
    return 0.0;
}
} // namespace detail

namespace
{
/// @brief A number with an optional disk-space unit found in a text.
struct DiskQuantity
{
    double value = 0.0;
    /// @brief Megabytes per unit; no value when no unit follows the number.
    std::optional<double> megabytes_per_unit;
    /// @brief Position after the number and its unit.
    std::size_t end = 0;
};

/// @brief Tells whether a character continues a word (as for `\b` in a regular expression).
///
/// @param character Character to classify.
/// @return True for ASCII letters, digits, and the underscore.
/// @throws None.
bool is_word_character(char character)
{
    return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

/// @brief Tells whether a number starts at a position: a digit, or a point before a digit.
///
/// @param text Text to inspect.
/// @param position Position to check.
/// @return True when a number starts there.
/// @throws None.
bool starts_disk_number(std::string_view text, std::size_t position)
{
    const auto is_digit = [text](std::size_t index)
    {
        return index < text.size() && std::isdigit(static_cast<unsigned char>(text[index])) != 0;
    };
    return is_digit(position) ||
           (position < text.size() && text[position] == '.' && is_digit(position + 1));
}

/// @brief Reads a disk-space unit (KB, KiB, MB, MiB, GB, GiB; any case) at a position.
///
/// @param text Text to inspect.
/// @param[in,out] position Start of the unit; moved past it when one is read.
/// @return Megabytes per unit, or no value when no unit ending a word starts there.
/// @throws None.
std::optional<double> read_disk_unit(std::string_view text, std::size_t &position)
{
    static constexpr std::array<std::pair<std::string_view, double>, 6> kUnits = {
        {{"kib", 1.0 / 1024.0},
         {"kb", 1.0 / 1024.0},
         {"mib", 1.0},
         {"mb", 1.0},
         {"gib", 1024.0},
         {"gb", 1024.0}}};
    for (const auto &[unit, megabytes] : kUnits)
    {
        const std::string_view rest = text.substr(std::min(position, text.size()));
        if (rest.size() < unit.size() ||
            (rest.size() > unit.size() && is_word_character(rest[unit.size()])))
            continue;
        if (std::equal(unit.begin(), unit.end(), rest.begin(), [](char expected, char actual)
                       { return std::tolower(static_cast<unsigned char>(actual)) == expected; }))
        {
            position += unit.size();
            return megabytes;
        }
    }
    return std::nullopt;
}

/// @brief Reads a number and an optional unit at a position where a number starts.
///
/// @details A comma followed by exactly three digits groups thousands (`1,200`);
/// a comma followed by other digits is a decimal comma (`4,2`). The unit may
/// follow after white space and must end a word.
///
/// @param text Text to read.
/// @param position Start of the number (see starts_disk_number()).
/// @return The quantity, or no value when the digits do not form a number.
/// @throws None.
std::optional<DiskQuantity> read_disk_quantity(std::string_view text, std::size_t position)
{
    const auto digits_from = [text](std::size_t index)
    {
        while (index < text.size() && std::isdigit(static_cast<unsigned char>(text[index])) != 0)
            ++index;
        return index;
    };
    std::size_t end = digits_from(position);
    std::string number(text.substr(position, end - position));
    if (end + 1 < text.size() && (text[end] == '.' || text[end] == ',') &&
        std::isdigit(static_cast<unsigned char>(text[end + 1])) != 0)
    {
        const std::size_t fraction_end = digits_from(end + 1);
        const bool thousands = text[end] == ',' && fraction_end - end - 1 == 3;
        number.append(thousands ? "" : ".").append(text.substr(end + 1, fraction_end - end - 1));
        end = fraction_end;
    }
    DiskQuantity quantity;
    const auto [ptr, error] = std::from_chars(number.data(), number.data() + number.size(),
                                              quantity.value, std::chars_format::general);
    if (error != std::errc{} || ptr != number.data() + number.size())
        return std::nullopt;
    quantity.end = end;
    std::size_t unit_position = end;
    while (unit_position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[unit_position])) != 0)
        ++unit_position;
    quantity.megabytes_per_unit = read_disk_unit(text, unit_position);
    if (quantity.megabytes_per_unit)
        quantity.end = unit_position;
    return quantity;
}

/// @brief Reads the upper end of a `-` or `to` range after a quantity, if there is one.
///
/// @param text Text to read.
/// @param position Position after the first quantity.
/// @return The second quantity, or no value when no range follows.
/// @throws None.
std::optional<DiskQuantity> read_disk_range_end(std::string_view text, std::size_t position)
{
    const auto skip_space = [text](std::size_t index)
    {
        while (index < text.size() && std::isspace(static_cast<unsigned char>(text[index])) != 0)
            ++index;
        return index;
    };
    position = skip_space(position);
    if (text.substr(position).starts_with('-'))
        position = skip_space(position + 1);
    else if (position + 1 < text.size() &&
             std::tolower(static_cast<unsigned char>(text[position])) == 't' &&
             std::tolower(static_cast<unsigned char>(text[position + 1])) == 'o')
        position = skip_space(position + 2);
    else
        return std::nullopt;
    return starts_disk_number(text, position) ? read_disk_quantity(text, position) : std::nullopt;
}

/// @brief Parses a disk-space quantity and converts it to megabytes.
///
/// @details Scans for the first number that has a unit (KB/KiB, MB/MiB, GB/GiB,
/// any case), skipping numbers without one, so "2 builds: 35 MB" gives 35 MB.
/// Ranges (`12 - 18 MB`, `1 GB to 2 GB`) use the upper bound, whose unit may be
/// the only one given. A decimal comma is accepted ("4,2 MB"). KB and KiB are
/// converted using 1024 units per megabyte, and GB and GiB using 1024 megabytes
/// per unit. Hand-written instead of a regular expression: this runs for every
/// package page.
///
/// @param text Text containing a disk-space amount and unit.
/// @return Parsed megabyte quantity, or no value when no number has a unit.
/// @throws None.
std::optional<double> parse_disk_space_value(std::string_view text)
{
    std::size_t position = 0;
    while (position < text.size())
    {
        if (!starts_disk_number(text, position))
        {
            ++position;
            continue;
        }
        const std::optional<DiskQuantity> first = read_disk_quantity(text, position);
        if (!first)
        {
            ++position;
            continue;
        }
        const std::optional<DiskQuantity> second = read_disk_range_end(text, first->end);
        const DiskQuantity &upper = second ? *second : *first;
        const std::optional<double> unit =
            upper.megabytes_per_unit ? upper.megabytes_per_unit : first->megabytes_per_unit;
        if (unit)
            return upper.value * *unit;
        position = std::max(upper.end, position + 1);
    }
    return std::nullopt;
}
/// @brief Tells whether a text mentions disk space, in any case.
/// @param text Title, cell, or paragraph text.
/// @return True when it contains "disk space".
/// @throws None.
bool has_disk_space_label(const std::string &text)
{
    return lowercase(text).find("disk space") != std::string::npos;
}

/// @brief Reads a disk-space estimate from the disk space column of a segmented list.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The estimate of the first active item whose disk space segment has one.
/// @throws None.
std::optional<double> disk_mb_from_segmented_lists(const pugi::xml_node &package_info,
                                                   std::string_view init_system)
{
    for (const pugi::xpath_node list_match : package_info.select_nodes(".//segmentedlist"))
    {
        const pugi::xml_node list = list_match.node();
        if (!matches_revision(list, init_system) || is_in_admonition(list, package_info))
        {
            continue;
        }

        std::size_t disk_space_index = 0;
        bool found_disk_space_title = false;
        for (const pugi::xml_node title : list.children("segtitle"))
        {
            if (has_disk_space_label(read_text(title, init_system)))
            {
                found_disk_space_title = true;
                break;
            }
            ++disk_space_index;
        }
        if (!found_disk_space_title)
        {
            continue;
        }

        for (const pugi::xml_node item : list.children("seglistitem"))
        {
            if (!matches_revision(item, init_system) || is_in_admonition(item, package_info))
            {
                continue;
            }
            std::size_t segment_index = 0;
            for (const pugi::xml_node segment : item.children("seg"))
            {
                if (segment_index++ != disk_space_index)
                {
                    continue;
                }
                if (const auto estimate = parse_disk_space_value(read_text(segment, init_system)))
                {
                    return estimate;
                }
                break;
            }
        }
    }
    return std::nullopt;
}

/// @brief Reads a disk-space estimate from a table: the disk space column, labeled in this
/// row or an earlier one, else another cell of the row.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The first estimate found.
/// @throws None.
std::optional<double> disk_mb_from_tables(const pugi::xml_node &package_info,
                                          std::string_view init_system)
{
    for (const pugi::xpath_node table_match :
         package_info.select_nodes(".//table | .//informaltable"))
    {
        const pugi::xml_node table = table_match.node();
        if (!matches_revision(table, init_system) || is_in_admonition(table, package_info))
        {
            continue;
        }

        std::optional<std::size_t> disk_space_column;
        for (const pugi::xpath_node row_match : table.select_nodes(".//row | .//tr"))
        {
            const pugi::xml_node row = row_match.node();
            if (!matches_revision(row, init_system) || is_in_admonition(row, package_info))
            {
                continue;
            }

            const std::vector<std::string> cells =
                active_cell_texts(row, package_info, init_system);

            for (std::size_t index = 0; index < cells.size(); ++index)
            {
                if (has_disk_space_label(cells[index]))
                {
                    disk_space_column = index;
                    break;
                }
            }
            if (disk_space_column && *disk_space_column < cells.size())
            {
                if (const auto estimate = parse_disk_space_value(cells[*disk_space_column]))
                {
                    return estimate;
                }
            }
            if (disk_space_column && *disk_space_column < cells.size())
            {
                for (std::size_t index = 0; index < cells.size(); ++index)
                {
                    if (index != *disk_space_column)
                    {
                        if (const auto estimate = parse_disk_space_value(cells[index]))
                        {
                            return estimate;
                        }
                    }
                }
            }
        }
    }
    return std::nullopt;
}

/// @brief Reads a disk-space estimate from the first active paragraph that mentions disk
/// space and gives an amount.
/// @param package_info Package information section.
/// @param init_system Active init-system revision.
/// @return The estimate found.
/// @throws None.
std::optional<double> disk_mb_from_paragraphs(const pugi::xml_node &package_info,
                                              std::string_view init_system)
{
    for (const pugi::xpath_node paragraph_match : package_info.select_nodes(".//para"))
    {
        const pugi::xml_node paragraph = paragraph_match.node();
        if (!matches_revision(paragraph, init_system) || is_in_admonition(paragraph, package_info))
        {
            continue;
        }
        const std::string paragraph_text = read_text(paragraph, init_system);
        if (!has_disk_space_label(paragraph_text))
        {
            continue;
        }
        if (const auto estimate = parse_disk_space_value(paragraph_text))
        {
            return estimate;
        }
    }
    return std::nullopt;
}
} // namespace

namespace detail
{
bool needs_internet_for_build(const pugi::xml_node &package_info, std::string_view init_system)
{
    for (const pugi::xpath_node &found : package_info.select_nodes(".//note"))
    {
        std::string text;
        collect_text_recursive(found.node(), init_system, text);
        std::string words;
        std::istringstream stream(text);
        for (std::string word; stream >> word;)
            words += (words.empty() ? "" : " ") + word;
        if (words.find("Internet connection is needed for building") != std::string::npos)
            return true;
    }
    return false;
}

double extract_estimated_disk_mb(const pugi::xml_node &package_info, std::string_view init_system)
{
    if (const auto estimate = disk_mb_from_segmented_lists(package_info, init_system))
        return *estimate;
    if (const auto estimate = disk_mb_from_tables(package_info, init_system))
        return *estimate;
    if (const auto estimate = disk_mb_from_paragraphs(package_info, init_system))
        return *estimate;
    return 0.0;
}
} // namespace detail

} // namespace alfs::parser
