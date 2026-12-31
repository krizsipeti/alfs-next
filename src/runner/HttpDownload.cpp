#include "alfs/runner/HttpDownload.hpp"

#include "alfs/core/AsciiText.hpp"
#include "alfs/runner/DownloadContent.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

namespace alfs::runner
{
void ensure_libcurl_initialized()
{
    static std::once_flag init_flag;
    static CURLcode init_result = CURLE_OK;
    std::call_once(init_flag, []() { init_result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    if (init_result != CURLE_OK)
        throw std::runtime_error(std::string("Unable to initialize libcurl: ") +
                                 curl_easy_strerror(init_result));
}

namespace
{
using CurlHandle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

/// @brief User-Agents offered to servers: Wget, two browsers, and curl.
constexpr std::array<const char *, 4> kUserAgents = {
    "Wget/1.21.4", "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) Gecko/20100101 Firefox/136.0",
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36",
    "curl/8.12.1"};

/// @brief Waits between attempts: 2, 5, 12, then 25 seconds.
constexpr std::array<long long, 4> kBackoffSeconds{2, 5, 12, 25};

/// @brief Picks the User-Agent of the next attempt.
/// @param index Index of the current User-Agent in kUserAgents.
/// @param http_code HTTP status of the failed attempt.
/// @return After 403 or 429 the other browser; otherwise the next User-Agent in turn.
/// @throws None.
std::size_t next_user_agent(std::size_t index, long http_code)
{
    if (http_code == 403 || http_code == 429)
        return index == 1 ? 2 : 1;
    return (index + 1) % kUserAgents.size();
}

/// @brief Names the kind of a User-Agent for retry messages.
/// @param index Index in kUserAgents.
/// @return "Wget", "browser", or "curl".
/// @throws None.
std::string_view user_agent_profile(std::size_t index)
{
    if (index == 0)
        return "Wget";
    return index == 1 || index == 2 ? "browser" : "curl";
}

/// @brief Appends received bytes to the output stream.
size_t write_body(char *data, size_t size, size_t count, void *user_data)
{
    auto *output = static_cast<std::ofstream *>(user_data);
    const size_t total = size * count;
    if (total == 0)
        return 0;
    output->write(data, static_cast<std::streamsize>(total));
    return *output ? total : 0;
}

/// @brief Reports progress and aborts the transfer once a stop is requested.
/// @return Non-zero to abort (CURLE_ABORTED_BY_CALLBACK, never retried).
int transfer_progress(void *client, curl_off_t total, curl_off_t now, curl_off_t /*ultotal*/,
                      curl_off_t /*ulnow*/)
{
    const auto *options = static_cast<const HttpDownloadOptions *>(client);
    if (options->should_stop && options->should_stop())
        return 1;
    if (options->on_progress)
        options->on_progress(static_cast<long long>(total), static_cast<long long>(now));
    return 0;
}

/// @brief Limits a transfer and its redirects to the network schemes.
/// @param curl Transfer handle.
/// @param allow_file Whether the first request may be `file://`.
/// @throws None.
void restrict_protocols(CURL *curl, bool allow_file)
{
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR,
                     allow_file ? "http,https,ftp,file" : "http,https,ftp");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https,ftp");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                     CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP |
                         (allow_file ? CURLPROTO_FILE : 0L));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                     CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
#endif
}

/// @brief Determines whether a failed attempt is worth repeating.
/// @param code Curl result.
/// @param http_code HTTP status, or 0.
/// @param redirected Whether the request was redirected; 404 and 410 count then.
/// @return True for rate limits, access challenges, server errors, a file missing on a
///         redirected-to mirror, an empty or rejected body, and transient transport errors.
/// @throws None.
bool is_retryable(CURLcode code, long http_code, bool redirected)
{
    if (code == CURLE_HTTP_RETURNED_ERROR)
        return http_code == 403 || http_code == 408 || http_code == 429 ||
               (http_code >= 500 && http_code <= 599) ||
               (redirected && (http_code == 404 || http_code == 410));
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
           code == CURLE_PARTIAL_FILE || code == CURLE_OPERATION_TIMEDOUT ||
           code == CURLE_SSL_CONNECT_ERROR || code == CURLE_GOT_NOTHING ||
           code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR;
}

/// @brief Sleeps, waking early when a stop is requested.
/// @param seconds Wait.
/// @param should_stop Optional stop predicate.
/// @return False when a stop was requested.
/// @throws None.
bool wait_unless_stopped(long long seconds, const std::function<bool()> &should_stop)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < until)
    {
        if (should_stop && should_stop())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return !(should_stop && should_stop());
}

/// @brief Outcome of one transfer attempt.
struct Attempt
{
    CURLcode code = CURLE_OK;
    long http_code = 0;
    std::string served_url;
    std::string error;
    std::uintmax_t size = 0;
    /// @brief Retry-After of the response in seconds, or 0.
    long long retry_after = 0;
};

/// @brief Turns a finished transfer whose body is empty or does not fit its name into a failure.
/// @param destination File the transfer wrote.
/// @param options Options with the content name.
/// @param content_type Content-Type of the response, or empty.
/// @param[in,out] attempt Result; changed when the body is rejected.
/// @throws std::runtime_error If the file cannot be read.
void reject_unusable_body(const std::filesystem::path &destination,
                          const HttpDownloadOptions &options, std::string_view content_type,
                          Attempt &attempt)
{
    std::error_code size_error;
    attempt.size = std::filesystem::file_size(destination, size_error);
    if (size_error)
        throw std::runtime_error("Unable to inspect downloaded file " + destination.string() +
                                 ": " + size_error.message());
    if (attempt.size == 0)
    {
        attempt.code = CURLE_GOT_NOTHING;
        attempt.error = attempt.http_code > 0 ? "the server sent an empty body (HTTP " +
                                                    std::to_string(attempt.http_code) + ", 0 bytes)"
                                              : "the download was empty (0 bytes)";
        return;
    }
    if (options.content_name.empty())
        return;
    DownloadContentCheck check =
        check_downloaded_content(destination, options.content_name, content_type);
    if (check.verdict == DownloadContentVerdict::Ok)
        return;
    if (check.verdict == DownloadContentVerdict::Html)
    {
        attempt.code = CURLE_HTTP_RETURNED_ERROR;
        attempt.http_code = 403; // the retry switches to a browser User-Agent
    }
    else
        attempt.code = CURLE_GOT_NOTHING;
    attempt.error = std::move(check.reason);
}

/// @brief Runs one transfer into the destination and checks what arrived.
/// @param curl Fresh transfer handle.
/// @param url URL to request.
/// @param destination File receiving the body (truncated).
/// @param options Limits and hooks.
/// @param user_agent User-Agent header.
/// @param authorization Authorization header to send, or empty (github_authorization()).
/// @return The attempt; its error is empty when a usable body arrived.
/// @throws std::runtime_error If the destination cannot be written or inspected.
Attempt perform_attempt(CURL *curl, const std::string &url,
                        const std::filesystem::path &destination,
                        const HttpDownloadOptions &options, const char *user_agent,
                        const std::string &authorization)
{
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to write " + destination.string());
    std::array<char, CURL_ERROR_SIZE> error_buffer{};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    restrict_protocols(curl, options.allow_file_url);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, options.connect_timeout_seconds);
    // No limit on the whole transfer: a large archive on a slow line may take hours.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, options.low_speed_bytes);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, options.low_speed_seconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &output);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, transfer_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &options);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer.data());
    // The GitHub REST API takes a bearer token (GITHUB_TOKEN) to raise its rate
    // limit; no other request carries it (github_authorization()). libcurl strips
    // the header again when a redirect leads to another host (7.58.0 and newer).
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> request_headers(
        authorization.empty() ? nullptr : curl_slist_append(nullptr, authorization.c_str()),
        &curl_slist_free_all);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request_headers.get());

    Attempt attempt;
    attempt.code = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &attempt.http_code);
    const char *effective_url = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective_url);
    attempt.served_url = effective_url == nullptr ? url : effective_url;
    curl_off_t retry_after = 0;
    if (curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after) == CURLE_OK)
        attempt.retry_after = static_cast<long long>(retry_after);
    const char *content_type = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
    output.close();
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);

    if (attempt.code == CURLE_OK && output)
        reject_unusable_body(destination, options, content_type == nullptr ? "" : content_type,
                             attempt);
    else if (attempt.code == CURLE_OK)
        attempt.error = "unable to write " + destination.string();
    else if (attempt.code == CURLE_ABORTED_BY_CALLBACK)
        attempt.error = "stopped by request";
    else
        attempt.error =
            error_buffer[0] != '\0' ? error_buffer.data() : curl_easy_strerror(attempt.code);
    return attempt;
}

/// @brief Seconds to wait after a failed attempt.
/// @param attempt Number of the failed attempt, from 1.
/// @param failed The failed attempt, for its status and Retry-After.
/// @return The back-off step, or a longer Retry-After (at most 60) on 429 and 503.
/// @throws None.
long long retry_delay_seconds(int attempt, const Attempt &failed)
{
    const std::size_t step =
        std::min(static_cast<std::size_t>(attempt - 1), kBackoffSeconds.size() - 1);
    long long delay = kBackoffSeconds.at(step);
    if ((failed.http_code == 429 || failed.http_code == 503) && failed.retry_after > 0)
        delay = std::max(delay, std::clamp<long long>(failed.retry_after, 1, 60));
    return delay;
}
} // namespace

bool is_downloadable_url(std::string_view url, bool allow_file)
{
    std::string scheme(url.substr(0, std::min<std::size_t>(url.size(), 8)));
    std::ranges::transform(scheme, scheme.begin(), core::ascii_lower_char);
    return scheme.starts_with("http://") || scheme.starts_with("https://") ||
           scheme.starts_with("ftp://") || (allow_file && scheme.starts_with("file://"));
}

namespace
{

/// @brief Tells whether a bearer token may be sent to an API base URL.
///
/// @details https always; plain http only to a loopback host (the test servers, and
/// a mirror on the same machine), never in cleartext to a remote host; any other
/// scheme never.
/// @param base API base without a trailing `/` (github_authorization() strips it).
/// @return True when sending a token to @p base cannot leak it in cleartext.
/// @throws std::bad_alloc If a lowered host cannot be stored.
bool token_may_be_sent_to(std::string_view base)
{
    const std::string lowered =
        core::ascii_lower(base.substr(0, std::min<std::size_t>(base.size(), 8)));
    if (lowered.starts_with("https://"))
        return true;
    if (!lowered.starts_with("http://"))
        return false;
    std::string_view authority = base.substr(7);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    std::string_view host = authority;
    if (host.starts_with("["))
    {
        const std::size_t close = host.find(']');
        host = close == std::string_view::npos ? std::string_view{} : host.substr(0, close + 1);
    }
    else if (const std::size_t colon = host.find(':'); colon != std::string_view::npos)
        host = host.substr(0, colon);
    const std::string lowered_host = core::ascii_lower(host);
    return lowered_host == "127.0.0.1" || lowered_host == "localhost" || lowered_host == "::1" ||
           lowered_host == "[::1]";
}

/// @brief Tells whether an environment token can be sent as a header value.
/// @param token Token text.
/// @return True for non-empty text without white space or control characters (which
///         would break out of the header line).
/// @throws None.
bool usable_token(std::string_view token)
{
    return !token.empty() && std::ranges::none_of(token, [](char ch) { return ch <= ' '; });
}

} // namespace

std::string github_authorization(const std::string &url, const std::string &api_base)
{
    // Only URLs under the API base, so a token never reaches another server alfs-next
    // downloads from; libcurl strips the header again when a redirect leads to another
    // host (7.58.0 and newer).
    std::string base = api_base;
    while (!base.empty() && base.back() == '/')
        base.pop_back();
    if (base.empty() || !url.starts_with(base + "/") || !token_may_be_sent_to(base))
        return {};
#if LIBCURL_VERSION_NUM < 0x073A00
    // Before 7.58.0 libcurl does not strip an Authorization header when a redirect
    // leads to another host, so the token must not be attached at all.
    return {};
#endif
    for (const char *name : {"GITHUB_TOKEN", "GH_TOKEN"})
    {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
        if (const char *token = std::getenv(name); token != nullptr && usable_token(token))
            return "Authorization: Bearer " + std::string(token);
    }
    return {};
}

HttpDownloadResult http_download(const std::string &url, const std::filesystem::path &destination,
                                 const HttpDownloadOptions &options)
{
    HttpDownloadResult result;
    result.served_url = url;
    if (!is_downloadable_url(url, options.allow_file_url))
    {
        result.error = "not an http://, https://, or ftp:// URL";
        return result;
    }
    ensure_libcurl_initialized();

    // One header for all attempts: the URL and the API base do not change between them.
    const std::string authorization = github_authorization(url, options.github_api_base);
    const int max_attempts = std::max(0, options.retries) + 1;
    std::size_t agent = 0;
    for (int attempt_number = 1;; ++attempt_number)
    {
        const CurlHandle curl(curl_easy_init(), curl_easy_cleanup);
        if (!curl)
        {
            result.error = "unable to allocate a libcurl handle";
            break;
        }
        const char *user_agent =
            options.user_agent.empty() ? kUserAgents.at(agent) : options.user_agent.c_str();
        const Attempt attempt =
            perform_attempt(curl.get(), url, destination, options, user_agent, authorization);
        result.http_code = attempt.http_code;
        result.served_url = attempt.served_url;
        result.error = attempt.error;
        result.size = attempt.size;
        if (attempt.error.empty())
        {
            result.ok = true;
            return result;
        }
        result.stopped = attempt.code == CURLE_ABORTED_BY_CALLBACK;
        const bool redirected = attempt.served_url != url;
        if (result.stopped || attempt_number >= max_attempts ||
            !is_retryable(attempt.code, attempt.http_code, redirected))
            break;

        if (options.user_agent.empty())
            agent = next_user_agent(agent, attempt.http_code);
        DownloadRetry retry;
        retry.attempt = attempt_number;
        retry.max_attempts = max_attempts;
        retry.reason = attempt.http_code > 0 && attempt.code != CURLE_GOT_NOTHING
                           ? "HTTP " + std::to_string(attempt.http_code)
                           : attempt.error;
        retry.served_url = attempt.served_url;
        retry.redirected = redirected;
        retry.delay_seconds = retry_delay_seconds(attempt_number, attempt);
        retry.user_agent_profile = options.user_agent.empty() ? user_agent_profile(agent) : "fixed";
        if (options.on_retry)
            options.on_retry(retry);
        if (!wait_unless_stopped(retry.delay_seconds, options.should_stop))
        {
            result.stopped = true;
            result.error = "stopped by request";
            break;
        }
    }
    std::error_code ignored;
    std::filesystem::remove(destination, ignored);
    return result;
}

long long http_content_length(const std::string &url, const HttpDownloadOptions &options)
{
    if (!is_downloadable_url(url))
        return -1;
    ensure_libcurl_initialized();
    const CurlHandle curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        return -1;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    restrict_protocols(curl.get(), false);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, options.connect_timeout_seconds);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, options.connect_timeout_seconds * 2);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT,
                     options.user_agent.empty() ? kUserAgents.front() : options.user_agent.c_str());
    if (curl_easy_perform(curl.get()) != CURLE_OK)
        return -1;
    curl_off_t length = -1;
    if (curl_easy_getinfo(curl.get(), CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length) != CURLE_OK)
        return -1;
    return static_cast<long long>(length);
}
} // namespace alfs::runner
