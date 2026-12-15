#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief What a finished download turned out to contain.
enum class DownloadContentVerdict : std::uint8_t
{
    /// @brief The body is plausible for the file name.
    Ok,
    /// @brief The body (or its Content-Type) is an HTML page.
    Html,
    /// @brief An archive name whose body carries no known archive signature.
    NotArchive
};

/// @brief Result of check_downloaded_content().
struct DownloadContentCheck
{
    DownloadContentVerdict verdict = DownloadContentVerdict::Ok;
    /// @brief Why the body was rejected; empty for DownloadContentVerdict::Ok.
    std::string reason;
};

/// @brief Tells whether a file name names a compressed or plain archive.
///
/// @param filename Artifact file name (case is ignored).
/// @return True for `.tar.xz`, `.tar.gz`, `.tar.bz2`, `.tar.zst`, `.tgz`, `.tar`, and `.zip`.
/// @throws None.
[[nodiscard]] bool is_archive_filename(std::string_view filename);

/// @brief Tells whether the start of a file carries a known archive signature.
///
/// @details Accepts xz (`FD 37 7A 58 5A 00`), gzip (`1F 8B`), bzip2 (`BZh`),
/// zstd (`28 B5 2F FD`), zip (`PK\x03\x04`), and a plain tar header (`ustar` at
/// offset 257). Any of them is accepted for any archive name, so a mirror that
/// recompresses or a misnamed file is left to the extractor and the checksum.
///
/// @param head The first bytes of the file (at least 262 for a plain tar).
/// @return True when one of the signatures matches.
/// @throws None.
[[nodiscard]] bool has_archive_signature(std::string_view head);

/// @brief Tells whether the start of a file is an HTML document.
///
/// @details Skips a UTF-8 byte-order mark, white space, `<?xml ...?>`
/// declarations, and `<!-- ... -->` comments, then looks (ignoring case) for
/// `<!doctype html`, `<html`, `<head`, or `<body` ending the tag name.
///
/// @param head The first bytes of the file.
/// @return True when an HTML start follows the skipped prologue.
/// @throws None.
[[nodiscard]] bool looks_like_html(std::string_view head);

/// @brief Tells whether a Content-Type header value announces HTML.
///
/// @param content_type Header value as libcurl reports it (may be empty).
/// @return True for `text/html` and `application/xhtml+xml`, with any parameters.
/// @throws None.
[[nodiscard]] bool is_html_content_type(std::string_view content_type);

/// @brief Checks the bytes of a downloaded source against its file name.
///
/// @details An archive name needs a known archive signature (see
/// has_archive_signature()), whatever the server said its type was. Any other
/// name (patches, scripts, fonts, ...) is rejected when the server announced
/// HTML or the body starts like an HTML page, unless the name itself ends in
/// `.html` or `.htm`. Empty files are the caller's concern.
///
/// @param path Downloaded file.
/// @param filename Artifact file name the download is for.
/// @param content_type Content-Type of the response, or empty when unknown.
/// @return The verdict and, for a rejection, a reason naming what was found.
/// @throws std::runtime_error If the file cannot be opened or read.
[[nodiscard]] DownloadContentCheck check_downloaded_content(const std::filesystem::path &path,
                                                            std::string_view filename,
                                                            std::string_view content_type);
} // namespace alfs::runner
