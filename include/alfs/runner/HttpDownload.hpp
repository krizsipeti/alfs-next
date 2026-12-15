#pragma once
#include <filesystem>
#include <string>

namespace alfs::runner
{
/// @brief Initializes libcurl once per process (thread-safe).
/// @throws std::runtime_error If libcurl cannot be initialized.
void ensure_libcurl_initialized();

/// @brief Transfer limits for http_download().
struct HttpDownloadOptions
{
    /// @brief Seconds allowed for establishing a connection.
    long connect_timeout_seconds = 30;
    /// @brief Extra attempts after a transient failure (timeouts, 408, 429, 5xx).
    int retries = 2;
    /// @brief Abort when slower than low_speed_bytes per second for this long.
    long low_speed_seconds = 60;
    /// @brief Minimum transfer speed in bytes per second.
    long low_speed_bytes = 1024;
    /// @brief User-Agent header.
    std::string user_agent = "alfs-next";
};

/// @brief Outcome of http_download().
struct HttpDownloadResult
{
    bool ok = false;
    /// @brief Last HTTP status, or 0 when none was received.
    long http_code = 0;
    /// @brief libcurl error description for a failed transfer.
    std::string error;
};

/// @brief Downloads an http(s) or ftp URL into a file with libcurl.
///
/// @details Follows redirects (only to http, https, or ftp), treats HTTP
/// error statuses as failures, and retries transient failures with a short
/// back-off. Other URL schemes such as file:// are refused. The destination
/// is truncated for every attempt; the caller removes it on failure.
///
/// @param url Source URL.
/// @param destination File receiving the body.
/// @param options Transfer limits.
/// @return Success flag, HTTP status, and error description.
/// @throws std::runtime_error If libcurl cannot be initialized.
[[nodiscard]] HttpDownloadResult http_download(const std::string &url,
                                               const std::filesystem::path &destination,
                                               const HttpDownloadOptions &options = {});
/// @brief Asks a server for the size of a file without downloading it (HTTP HEAD).
///
/// @param url Source URL (http, https, or ftp).
/// @param options Connection limits.
/// @return Size in bytes, or -1 when the server does not report it or the request fails.
/// @throws std::runtime_error If libcurl cannot be initialized.
[[nodiscard]] long long http_content_length(const std::string &url,
                                            const HttpDownloadOptions &options = {});
} // namespace alfs::runner
