#include "alfs/runner/HttpDownload.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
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
/// @brief Appends received bytes to the output stream.
size_t write_body(char *data, size_t size, size_t count, void *user_data)
{
    auto *output = static_cast<std::ofstream *>(user_data);
    output->write(data, static_cast<std::streamsize>(size * count));
    return *output ? size * count : 0;
}

/// @brief Tells whether a failed transfer is worth another attempt.
bool is_transient(CURLcode code, long http_code)
{
    if (code == CURLE_HTTP_RETURNED_ERROR)
        return http_code == 408 || http_code == 429 || (http_code >= 500 && http_code <= 599);
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
           code == CURLE_PARTIAL_FILE || code == CURLE_OPERATION_TIMEDOUT ||
           code == CURLE_SSL_CONNECT_ERROR || code == CURLE_GOT_NOTHING ||
           code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR;
}

/// @brief Tells whether a URL uses a scheme alfs-next downloads from.
bool has_network_scheme(const std::string &url)
{
    return url.starts_with("http://") || url.starts_with("https://") || url.starts_with("ftp://");
}
} // namespace

HttpDownloadResult http_download(const std::string &url, const std::filesystem::path &destination,
                                 const HttpDownloadOptions &options)
{
    HttpDownloadResult result;
    if (!has_network_scheme(url))
    {
        result.error = "unsupported URL scheme (only http, https, and ftp)";
        return result;
    }
    ensure_libcurl_initialized();

    const int attempts = std::max(1, options.retries + 1);
    for (int attempt = 1; attempt <= attempts; ++attempt)
    {
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        if (!output)
        {
            result.error = "unable to write " + destination.string();
            return result;
        }
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
        if (!curl)
        {
            result.error = "unable to allocate a libcurl handle";
            return result;
        }
        std::array<char, CURL_ERROR_SIZE> error_buffer{};
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https,ftp");
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS_STR, "http,https,ftp");
#else
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS,
                         CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS,
                         CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
#endif
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, options.connect_timeout_seconds);
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, options.low_speed_bytes);
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, options.low_speed_seconds);
        curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, options.user_agent.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write_body);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &output);
        curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, error_buffer.data());

        const CURLcode code = curl_easy_perform(curl.get());
        result.http_code = 0;
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &result.http_code);
        output.close();
        if (code == CURLE_OK && output)
        {
            result.ok = true;
            result.error.clear();
            return result;
        }
        result.error = error_buffer[0] != '\0' ? std::string(error_buffer.data())
                                               : std::string(curl_easy_strerror(code));
        if (code == CURLE_OK)
            result.error = "unable to write " + destination.string();
        if (attempt == attempts || !is_transient(code, result.http_code))
            break;
        std::this_thread::sleep_for(std::chrono::seconds(attempt));
    }
    return result;
}

long long http_content_length(const std::string &url, const HttpDownloadOptions &options)
{
    if (!has_network_scheme(url))
        return -1;
    ensure_libcurl_initialized();
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                   curl_easy_cleanup);
    if (!curl)
        return -1;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https,ftp");
    curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS_STR, "http,https,ftp");
#else
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
    curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS,
                     CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
#endif
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, options.connect_timeout_seconds);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, options.connect_timeout_seconds * 2);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, options.user_agent.c_str());
    if (curl_easy_perform(curl.get()) != CURLE_OK)
        return -1;
    curl_off_t length = -1;
    if (curl_easy_getinfo(curl.get(), CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length) != CURLE_OK)
        return -1;
    return static_cast<long long>(length);
}
} // namespace alfs::runner
