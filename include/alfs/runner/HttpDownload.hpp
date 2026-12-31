#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief Initializes libcurl once per process (thread-safe).
/// @throws std::runtime_error If libcurl cannot be initialized.
void ensure_libcurl_initialized();

/// @brief Default base URL of GitHub's REST API.
///
/// @details The one literal every default comes from (`HttpDownloadOptions`,
/// `http_text_fetcher()`, `UpstreamEndpoints`), so the downloads that may carry
/// `GITHUB_TOKEN` cannot drift apart from the API the release lists are read from.
inline constexpr std::string_view kDefaultGithubApiBase = "https://api.github.com";

/// @brief A failed attempt that http_download() is about to repeat.
struct DownloadRetry
{
    /// @brief Number of the failed attempt, from 1.
    int attempt = 0;
    /// @brief Attempts allowed in total.
    int max_attempts = 0;
    /// @brief Why the attempt failed: "HTTP <status>" or the transfer error.
    std::string reason;
    /// @brief URL that answered after redirects.
    std::string served_url;
    /// @brief Whether the request was redirected to another URL.
    bool redirected = false;
    /// @brief Seconds until the next attempt.
    long long delay_seconds = 0;
    /// @brief Kind of the next attempt's User-Agent: "Wget", "browser", or "curl".
    std::string_view user_agent_profile;
};

/// @brief Transfer limits and hooks for http_download().
struct HttpDownloadOptions
{
    /// @brief Seconds allowed for establishing a connection.
    long connect_timeout_seconds = 30;
    /// @brief Extra attempts after a retryable failure (see http_download()).
    int retries = 2;
    /// @brief Give up when slower than low_speed_bytes per second for this long.
    long low_speed_seconds = 45;
    /// @brief Minimum transfer speed in bytes per second.
    long low_speed_bytes = 1024;
    /// @brief Fixed User-Agent header; empty rotates Wget, browser, and curl ones.
    std::string user_agent;
    /// @brief File name the body is for; when set, a body that does not fit it
    ///        (check_downloaded_content()) fails the attempt.
    std::string content_name;
    /// @brief Accept a `file://` URL for the first request (tests only); a
    ///        redirect never leads to one.
    bool allow_file_url = false;
    /// @brief Base URL of the GitHub API whose requests may carry the token
    ///        (github_authorization()); kDefaultGithubApiBase by default.
    std::string github_api_base = std::string(kDefaultGithubApiBase);
    /// @brief Polled during the transfer and the waits; true aborts the download.
    std::function<bool()> should_stop;
    /// @brief Receives the expected total (0 when unknown) and the bytes so far.
    std::function<void(long long total, long long now)> on_progress;
    /// @brief Told about each retry before its wait.
    std::function<void(const DownloadRetry &retry)> on_retry;
};

/// @brief Outcome of http_download().
struct HttpDownloadResult
{
    bool ok = false;
    /// @brief Last HTTP status, or 0 when none was received.
    long http_code = 0;
    /// @brief Why the download failed; empty on success.
    std::string error;
    /// @brief URL that answered the last attempt, after redirects.
    std::string served_url;
    /// @brief Size of the downloaded file.
    std::uintmax_t size = 0;
    /// @brief Whether should_stop ended the download.
    bool stopped = false;
};

/// @brief Tells whether a URL uses a scheme alfs-next downloads from.
/// @param url Candidate URL; the scheme is compared without regard to case.
/// @param allow_file Whether `file://` is accepted too (tests).
/// @return True for `http://`, `https://`, `ftp://`, and with @p allow_file `file://`.
/// @throws None.
[[nodiscard]] bool is_downloadable_url(std::string_view url, bool allow_file = false);

/// @brief The Authorization header a request to GitHub's REST API carries.
///
/// @details `GITHUB_TOKEN` (or `GH_TOKEN`, as GitHub Actions names it) raises the
/// API's limit of 60 unauthenticated requests per hour. The header is built only
/// for URLs under @p api_base (default kDefaultGithubApiBase), only over https
/// (plain http only to a loopback base, as the tests use), and only with a libcurl
/// that strips an Authorization header when a redirect leads to another host
/// (7.58.0 and newer), so no other download of alfs-next carries the token.
///
/// @param url URL about to be requested.
/// @param api_base Base URL of the GitHub API the request goes to; a trailing `/`
///        is ignored.
/// @return `Authorization: Bearer <token>`, or empty without a usable token, for a
///         URL outside @p api_base, or when sending it would not be safe.
/// @throws None.
[[nodiscard]] std::string
github_authorization(const std::string &url,
                     const std::string &api_base = std::string(kDefaultGithubApiBase));

/// @brief Downloads an http(s) or ftp URL into a file with libcurl.
///
/// @details The one libcurl transfer of alfs-next (sources, `prefetch`, kernel
/// firmware, kernel.org). It follows redirects only to http, https, or ftp,
/// treats HTTP error statuses as failures, and has no limit on the whole
/// transfer, only the low-speed limit. An empty body fails the attempt, and so
/// does a body that does not fit `content_name`; an HTML page counts as HTTP
/// 403. Retried are timeouts, connection and TLS errors, an empty or rejected
/// body, HTTP 403/408/429/5xx, and 404/410 after a redirect (a redirector picks
/// another mirror for the next request). Waits grow 2, 5, 12, then 25 seconds
/// (a longer Retry-After, at most 60, counts on 429 and 503), and after 403 or
/// 429 the next attempt uses a browser User-Agent. The destination is truncated
/// for every attempt and removed when the download fails.
///
/// @param url Source URL.
/// @param destination File receiving the body.
/// @param options Transfer limits and hooks.
/// @return Success flag, HTTP status, served URL, size, and the error.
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
