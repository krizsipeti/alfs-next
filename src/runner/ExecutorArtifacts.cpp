#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/DownloadContent.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <curl/curl.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Maximum workers used to download one package's missing artifacts.
constexpr std::size_t kMaxPackageDownloadWorkers = 4;

std::string file_digest(const std::filesystem::path &path, const std::string &algorithm)
{
    const std::string normalized_algorithm = detail::lowercase(algorithm);
    const EVP_MD *digest_type = nullptr;
    if (normalized_algorithm == "sha256")
        digest_type = EVP_sha256();
    else if (normalized_algorithm == "md5")
        digest_type = EVP_md5();
    else
        throw std::runtime_error("Unsupported checksum algorithm '" + algorithm + "'.");

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                    EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), digest_type, nullptr) != 1)
        throw std::runtime_error("Unable to initialize checksum for " + path.string() + ".");

    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read source file for checksum: " + path.string());

    std::array<char, 32768> buffer{};
    while (input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0 &&
            EVP_DigestUpdate(context.get(), buffer.data(), static_cast<size_t>(count)) != 1)
            throw std::runtime_error("Unable to calculate checksum for " + path.string() + ".");
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading source file for checksum: " + path.string());

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1)
        throw std::runtime_error("Unable to finalize checksum for " + path.string() + ".");

    std::ostringstream result;
    result << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < digest_size; ++i)
        result << std::setw(2) << static_cast<unsigned int>(digest[i]);
    return result.str();
}

/// @brief Explains why a local file cannot serve as the source of its artifacts.
///
/// @details A zero-byte file is never a usable source, even when an artifact
/// records no checksum: it is what an interrupted copy or an empty HTTP body
/// leaves behind.
///
/// @param references Artifacts that share the file name.
/// @param path Local file to check.
/// @return Empty when the file is usable; otherwise the reason it is not.
/// @throws std::runtime_error If the checksum algorithm is unsupported.
std::string source_file_problem(const std::vector<const core::SourceArtifact *> &references,
                                const std::filesystem::path &path)
{
    std::error_code size_error;
    const auto size = std::filesystem::file_size(path, size_error);
    if (size_error)
        return "cannot read its size: " + size_error.message();
    if (size == 0)
        return "the file is empty (0 bytes)";
    for (const core::SourceArtifact *artifact : references)
    {
        if (artifact->checksum.empty())
            continue;
        const std::string actual = file_digest(path, artifact->hash_algo);
        if (detail::lowercase(actual) != detail::lowercase(artifact->checksum))
            return "checksum mismatch: expected " + artifact->checksum + ", got " + actual;
    }
    return {};
}

/// @brief Describes a finished transfer that delivered no bytes.
///
/// @param part_path File the transfer wrote.
/// @param http_code HTTP status of the transfer, or 0 for other protocols.
/// @return Empty when the file has content; otherwise the error text.
/// @throws None.
std::string empty_download_error(const std::filesystem::path &part_path, long http_code)
{
    std::error_code size_error;
    if (std::filesystem::file_size(part_path, size_error) != 0 || size_error)
        return {};
    if (http_code > 0)
        return "the server sent an empty body (HTTP " + std::to_string(http_code) + ", 0 bytes)";
    return "the download was empty (0 bytes)";
}

/// @brief Turns a transfer that succeeded but delivered unusable bytes into a failure.
///
/// @details An empty body and a body that is not an archive although the name
/// says it is become CURLE_GOT_NOTHING; an HTML page (a challenge or landing
/// page) becomes HTTP 403, so the retry switches to a browser User-Agent. Either
/// way the attempt fails and, once the retries are spent, the caller tries the
/// next mirror or the upstream URL.
///
/// @param part_path File the transfer wrote.
/// @param filename Artifact file name the download is for.
/// @param content_type Content-Type of the response, or empty when unknown.
/// @param[in,out] code Transfer result; changed when the body is rejected.
/// @param[in,out] http_code HTTP status; set to 403 for an HTML page.
/// @param[out] error Reason for the rejection; untouched when the body is kept.
/// @return True when the body was rejected.
/// @throws std::runtime_error If the downloaded file cannot be read.
bool reject_downloaded_body(const std::filesystem::path &part_path, std::string_view filename,
                            std::string_view content_type, CURLcode &code, long &http_code,
                            std::string &error)
{
    std::string empty_error = empty_download_error(part_path, http_code);
    if (!empty_error.empty())
    {
        code = CURLE_GOT_NOTHING;
        error = std::move(empty_error);
        return true;
    }
    DownloadContentCheck check = check_downloaded_content(part_path, filename, content_type);
    if (check.verdict == DownloadContentVerdict::Ok)
        return false;
    if (check.verdict == DownloadContentVerdict::Html)
    {
        code = CURLE_HTTP_RETURNED_ERROR;
        http_code = 403;
    }
    else
        code = CURLE_GOT_NOTHING;
    error = std::move(check.reason);
    return true;
}

/// @brief Generates a process- and thread-unique temporary path beside a cache entry.
///
/// @param destination Final cache file path.
/// @return Unique temporary path suitable for an atomic replacement.
/// @throws None.
std::filesystem::path unique_cache_temporary_path(const std::filesystem::path &destination)
{
    static std::atomic_size_t sequence{0};
    return destination.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid())) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

/// @brief Copies a file through a temporary path and atomically renames it into place.
///
/// @param source Existing file to copy.
/// @param destination Final file path to replace.
/// @param temporary_path Unique temporary file path on the destination filesystem.
/// @throws std::runtime_error If copying, cleanup, or atomic replacement fails.
void copy_file_atomically(const std::filesystem::path &source,
                          const std::filesystem::path &destination,
                          const std::filesystem::path &temporary_path)
{
    std::error_code error;
    std::filesystem::remove(temporary_path, error);
    if (error)
    {
        throw std::runtime_error("Unable to remove stale temporary copy " +
                                 temporary_path.string() + ": " + error.message());
    }

    error.clear();
    const bool copied = std::filesystem::copy_file(source, temporary_path, error);
    if (!copied || error)
    {
        const std::string copy_error = error ? error.message() : "file copy did not complete";
        std::error_code cleanup_error;
        std::filesystem::remove(temporary_path, cleanup_error);
        throw std::runtime_error("Unable to copy " + source.string() + " to " +
                                 temporary_path.string() + ": " + copy_error);
    }

    error.clear();
    std::filesystem::rename(temporary_path, destination, error);
    if (error)
    {
        std::error_code cleanup_error;
        std::filesystem::remove(temporary_path, cleanup_error);
        throw std::runtime_error("Unable to atomically replace " + destination.string() + ": " +
                                 error.message());
    }
}

std::string format_byte_size(std::uintmax_t bytes)
{
    static constexpr std::array<const char *, 5> units{"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    size_t unit_index = 0;
    while (value >= 1024.0 && unit_index + 1 < units.size())
    {
        value /= 1024.0;
        ++unit_index;
    }
    std::ostringstream formatted;
    if (unit_index == 0)
    {
        formatted << bytes << " " << units[unit_index];
    }
    else
    {
        const int precision = value >= 100.0 ? 1 : 2;
        formatted << std::fixed << std::setprecision(precision) << value << " "
                  << units[unit_index];
    }
    return formatted.str();
}

std::string format_artifact_label(const core::PackageNode &node,
                                  const core::SourceArtifact &artifact)
{
    if (!node.name.empty() && node.name != artifact.filename)
        return artifact.filename + " (" + node.name + ")";
    return artifact.filename;
}

/// @brief Tracks terminal and periodic logging state for one source download.
struct DownloadProgressState
{
    std::string label;
    std::string filename;
    std::mutex *output_mutex = nullptr;
    std::atomic_size_t *completed_count = nullptr;
    size_t total_count = 0;
    bool is_tty = false;
    int last_percent = -1;
    curl_off_t last_dlnow = -1;
    std::chrono::steady_clock::time_point last_render{};
    std::chrono::steady_clock::time_point last_live_log{};
    bool rendered_any = false;
};

/// @brief Renders serialized progress updates for one artifact transfer.
///
/// @param state Transfer label, batch counters, terminal mode, and last-rendered progress.
/// @param dltotal Total transfer size, when known.
/// @param dlnow Bytes transferred so far.
/// @param force Whether to render even if the state did not change.
void render_download_progress(DownloadProgressState &state, curl_off_t dltotal, curl_off_t dlnow,
                              bool force = false)
{
    if (!state.is_tty)
        return;

    const auto now = std::chrono::steady_clock::now();
    int percent = -1;
    if (dltotal > 0)
    {
        const curl_off_t clamped = std::clamp(dlnow, curl_off_t{0}, dltotal);
        percent = static_cast<int>((clamped * 100) / dltotal);
    }

    const bool elapsed =
        !state.rendered_any || (now - state.last_render) >= std::chrono::milliseconds(150);
    if (!force && state.rendered_any && percent == state.last_percent &&
        (!elapsed || dlnow == state.last_dlnow))
    {
        return;
    }

    std::ostringstream line;
    const size_t completed = state.completed_count->load(std::memory_order_relaxed);
    line << "\r\033[K[FETCH] (" << completed << "/" << state.total_count << ") " << state.label
         << ": ";
    if (percent >= 0)
    {
        line << std::setw(3) << percent << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(std::max(dlnow, curl_off_t{0})))
             << " / " << format_byte_size(static_cast<std::uintmax_t>(dltotal)) << ")";
    }
    else if (dlnow > 0)
    {
        line << "--% (" << format_byte_size(static_cast<std::uintmax_t>(dlnow)) << ")";
    }
    else
    {
        line << "  0%";
    }

    std::lock_guard lock(*state.output_mutex);
    std::cout << line.str() << std::flush;
    state.rendered_any = true;
    state.last_percent = percent;
    state.last_dlnow = dlnow;
    state.last_render = now;
}

/// @brief Logs transfer progress no more than once every five seconds.
///
/// @param state Transfer filename, output lock, and last-log timestamp.
/// @param dltotal Total transfer size, when known.
/// @param dlnow Bytes transferred so far.
/// @return None.
/// @throws None.
void log_download_progress(DownloadProgressState &state, curl_off_t dltotal, curl_off_t dlnow)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - state.last_live_log < std::chrono::seconds(5))
    {
        return;
    }

    std::ostringstream line;
    line << "[FETCH] " << state.filename << ": ";
    if (dltotal > 0)
    {
        const curl_off_t clamped = std::clamp(dlnow, curl_off_t{0}, dltotal);
        const double percentage =
            static_cast<double>(clamped) * 100.0 / static_cast<double>(dltotal);
        line << std::fixed << std::setprecision(1) << percentage << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(clamped)) << " / "
             << format_byte_size(static_cast<std::uintmax_t>(dltotal)) << ")";
    }
    else
    {
        line << format_byte_size(static_cast<std::uintmax_t>(std::max(dlnow, curl_off_t{0})))
             << " downloaded";
    }
    line << '\n';

    std::lock_guard lock(*state.output_mutex);
    if (state.is_tty)
    {
        std::cout << "\r\033[K";
    }
    std::cout << line.str() << std::flush;
    state.last_live_log = now;
}

size_t curl_write_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *output = static_cast<std::ofstream *>(userdata);
    const size_t total = size * nmemb;
    if (total == 0)
        return 0;
    output->write(ptr, static_cast<std::streamsize>(total));
    return *output ? total : 0;
}

/// @brief Emits terminal and periodic progress for an active curl transfer.
///
/// @param clientp Pointer to the transfer's DownloadProgressState.
/// @param dltotal Total download size, or zero when unknown.
/// @param dlnow Bytes received so far.
/// @param ultotal Upload size, unused for source downloads.
/// @param ulnow Bytes uploaded, unused for source downloads.
/// @return Zero to continue the transfer, non-zero to abort it once a stop was requested.
/// @throws None.
int curl_progress_callback(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                           curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
{
    auto *state = static_cast<DownloadProgressState *>(clientp);
    if (build_stop_requested())
        return 1; // aborts the transfer (CURLE_ABORTED_BY_CALLBACK), which is never retried
    log_download_progress(*state, dltotal, dlnow);
    render_download_progress(*state, dltotal, dlnow);
    return 0;
}

/// @brief Waits between download attempts, waking early when a stop is requested.
/// @param seconds Wait.
/// @return False when a stop was requested, so the caller gives up instead of retrying.
/// @throws None.
bool sleep_unless_stopped(long long seconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < until)
    {
        if (build_stop_requested())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return !build_stop_requested();
}

/// @brief Tells whether a source URL uses a scheme the build downloads.
/// @param url Candidate URL.
/// @param allow_file Whether `file://` is accepted too (tests).
/// @return True for `http://`, `https://`, `ftp://`, and with `allow_file` `file://`.
/// @throws None.
bool is_downloadable_url(std::string_view url, bool allow_file)
{
    std::string lower(url.substr(0, std::min<std::size_t>(url.size(), 8)));
    std::ranges::transform(lower, lower.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return lower.starts_with("http://") || lower.starts_with("https://") ||
           lower.starts_with("ftp://") || (allow_file && lower.starts_with("file://"));
}

/// @brief Determines whether a curl or HTTP failure is safe to retry.
///
/// @details A 404 or 410 after a redirect is retried too: redirectors such as
/// ftpmirror.gnu.org or downloads.sourceforge.net send each request to another
/// mirror, and only the one they picked lacks the file.
///
/// @param code Curl result for the completed transfer.
/// @param http_code HTTP response code, or zero when unavailable.
/// @param redirected Whether the request was redirected to another URL.
/// @return True for rate limits, access challenges, server errors, files missing
/// on a redirected-to mirror, and transient transport failures.
/// @throws None.
bool is_retryable_curl_error(CURLcode code, long http_code, bool redirected)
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

void ensure_curl_initialized()
{
    ensure_libcurl_initialized();
}

/// @brief User-Agents offered to servers: Wget, two browsers, and curl.
constexpr std::array<const char *, 4> kDownloadUserAgents = {
    "Wget/1.21.4", "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) Gecko/20100101 Firefox/136.0",
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36",
    "curl/8.12.1"};

/// @brief Outcome of one transfer attempt.
struct TransferResult
{
    CURLcode code = CURLE_OK;
    long http_code = 0;
    /// @brief URL that answered, after redirects.
    std::string served_url;
    /// @brief Why the attempt failed; empty when the file was downloaded.
    std::string error;
    /// @brief Size of the downloaded file.
    std::uintmax_t size = 0;
};

/// @brief Ends a progress line that a transfer left open.
/// @param progress Progress state of the transfer.
/// @throws None.
void end_progress_line(const DownloadProgressState &progress)
{
    if (!progress.rendered_any)
        return;
    const std::scoped_lock lock(*progress.output_mutex);
    std::cout << '\n';
}

/// @brief Counts a finished transfer and prints its completion line.
/// @param progress Progress state of the transfer.
/// @param size Size of the downloaded file.
/// @throws None.
void report_download_complete(const DownloadProgressState &progress, std::uintmax_t size)
{
    const std::scoped_lock lock(*progress.output_mutex);
    const size_t completed = progress.completed_count->fetch_add(1, std::memory_order_relaxed) + 1;
    if (progress.is_tty)
        std::cout << "\r\033[K";
    std::cout << "[FETCH] (" << completed << "/" << progress.total_count << ") " << progress.label
              << ": 100% (" << format_byte_size(size) << ")\n"
              << std::flush;
}

/// @brief Picks the User-Agent of the next attempt.
///
/// @param index Index of the current User-Agent in kDownloadUserAgents.
/// @param http_code HTTP status of the failed attempt.
/// @return After 403 or 429 the other browser; otherwise the next User-Agent in turn.
/// @throws None.
std::size_t next_user_agent(std::size_t index, long http_code)
{
    if (http_code == 403 || http_code == 429)
        return index == 1 ? 2 : 1;
    return (index + 1) % kDownloadUserAgents.size();
}

/// @brief Names the kind of a User-Agent for retry messages.
/// @param index Index in kDownloadUserAgents.
/// @return "Wget", "browser", or "curl".
/// @throws None.
std::string_view user_agent_profile(std::size_t index)
{
    if (index == 0)
        return "Wget";
    return index == 1 || index == 2 ? "browser" : "curl";
}

/// @brief Seconds to wait before the next attempt.
///
/// @param curl Handle of the failed transfer, for its Retry-After header.
/// @param attempt Number of the failed attempt, from 1.
/// @param http_code HTTP status of the failed attempt.
/// @return 2, 5, 12, then 25 seconds, or a longer Retry-After (at most 60) on 429 and 503.
/// @throws None.
long long retry_delay_seconds(CURL *curl, int attempt, long http_code)
{
    static constexpr std::array<long long, 4> kBackoff{2, 5, 12, 25};
    long long delay =
        kBackoff.at(std::min(static_cast<std::size_t>(attempt - 1), kBackoff.size() - 1));
    curl_off_t retry_after = 0;
    if ((http_code == 429 || http_code == 503) &&
        curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after) == CURLE_OK && retry_after > 0)
        delay = std::max(delay, std::clamp<long long>(static_cast<long long>(retry_after), 1, 60));
    return delay;
}

/// @brief Sets the URL, time limits, User-Agent, and callbacks of a transfer.
///
/// @param curl Transfer handle.
/// @param url URL to request.
/// @param options Build options with the connect timeout.
/// @param user_agent User-Agent header value.
/// @param output File receiving the body.
/// @param progress Progress state the callback updates.
/// @param error_buffer Buffer of CURL_ERROR_SIZE bytes for curl's error text.
/// @throws None.
void configure_transfer(CURL *curl, const std::string &url, const BuildOptions &options,
                        const char *user_agent, std::ofstream &output,
                        DownloadProgressState &progress, char *error_buffer)
{
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // Only the schemes a source can use; a redirect never leaves the network schemes.
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR,
                     options.allow_file_urls ? "http,https,ftp,file" : "http,https,ftp");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https,ftp");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                     CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP |
                         (options.allow_file_urls ? CURLPROTO_FILE : 0L));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                     CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FTP);
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, options.download_timeout);
    // No limit on the whole transfer: a large archive on a slow line may take
    // hours. A transfer slower than 1 KiB/s for 45 seconds is given up instead.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &output);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
}

/// @brief Runs one transfer into the temporary file and checks what arrived.
///
/// @param curl Transfer handle.
/// @param url URL to request.
/// @param part_path Temporary destination.
/// @param options Build options with the connect timeout.
/// @param user_agent User-Agent header value.
/// @param progress Progress state of the transfer.
/// @return The result; its error is empty when a usable body arrived.
/// @throws std::runtime_error If the temporary file cannot be opened or inspected.
TransferResult perform_transfer(CURL *curl, const std::string &url,
                                const std::filesystem::path &part_path, const BuildOptions &options,
                                const char *user_agent, DownloadProgressState &progress)
{
    std::ofstream output(part_path, std::ios::binary | std::ios::trunc);
    if (!output)
    {
        end_progress_line(progress);
        throw std::runtime_error("Unable to open temporary download file " + part_path.string() +
                                 ".");
    }
    std::array<char, CURL_ERROR_SIZE> error_buffer{};
    progress.last_percent = -1;
    progress.last_dlnow = -1;
    configure_transfer(curl, url, options, user_agent, output, progress, error_buffer.data());
    progress.last_live_log = std::chrono::steady_clock::now();

    TransferResult result;
    result.code = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.http_code);
    const char *effective_url = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective_url);
    result.served_url = effective_url == nullptr ? url : effective_url;
    const char *content_type = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
    output.close();
    if (result.code == CURLE_OK && output)
    {
        if (reject_downloaded_body(part_path, progress.filename,
                                   content_type == nullptr ? "" : content_type, result.code,
                                   result.http_code, result.error))
            return result;
        std::error_code size_error;
        result.size = std::filesystem::file_size(part_path, size_error);
        if (size_error)
        {
            end_progress_line(progress);
            throw std::runtime_error("Unable to inspect downloaded source file " +
                                     part_path.string() + ": " + size_error.message());
        }
        return result;
    }
    if (result.code == CURLE_OK)
        result.error = "Failed while writing downloaded file " + part_path.string();
    else
        result.error =
            error_buffer[0] != '\0' ? error_buffer.data() : curl_easy_strerror(result.code);
    return result;
}

/// @brief Prints why a transfer is retried and when.
///
/// @param progress Progress state of the transfer, for its file name and output mutex.
/// @param result Failed attempt.
/// @param redirected Whether the request was redirected; the mirror is named then.
/// @param delay Seconds until the next attempt.
/// @param attempt_text Attempt count and User-Agent of the next attempt.
/// @throws None.
void announce_retry(const DownloadProgressState &progress, const TransferResult &result,
                    bool redirected, long long delay, std::string_view attempt_text)
{
    std::string reason = result.http_code > 0 && result.code != CURLE_GOT_NOTHING
                             ? "HTTP " + std::to_string(result.http_code)
                             : result.error;
    if (redirected)
        reason.append(" from ").append(result.served_url);
    const std::scoped_lock lock(*progress.output_mutex);
    std::cout << "[FETCH] Retrying " << progress.filename << " after " << reason << " in " << delay
              << "s " << attempt_text << "...\n"
              << std::flush;
}

/// @brief Downloads one source artifact from a candidate URL with bounded retries.
///
/// @param node Package referencing the source artifact.
/// @param artifact Source artifact whose filename and label describe the transfer.
/// @param url Candidate download URL, either a mirror or the upstream location.
/// @param part_path Temporary destination for the download.
/// @param output_mutex Mutex protecting shared terminal progress output.
/// @param completed_count Atomic counter for artifacts whose transfers completed.
/// @param total_count Total number of missing artifacts in the download batch.
/// @param options Build options with the retry count and connect timeout.
/// @return The URL that served the file, after any redirects.
/// @throws std::runtime_error If the transfer or temporary-file operation fails;
///         the message names the mirror a redirect led to.
std::string download_artifact(const core::PackageNode &node, const core::SourceArtifact &artifact,
                              const std::string &url, const std::filesystem::path &part_path,
                              std::mutex &output_mutex, std::atomic_size_t &completed_count,
                              size_t total_count, const BuildOptions &options)
{
    ensure_curl_initialized();

    DownloadProgressState progress;
    progress.label = format_artifact_label(node, artifact);
    progress.filename = artifact.filename;
    progress.output_mutex = &output_mutex;
    progress.completed_count = &completed_count;
    progress.total_count = total_count;
    progress.is_tty = isatty(STDOUT_FILENO) == 1;

    if (progress.is_tty)
        render_download_progress(progress, 0, 0, true);
    else
    {
        const std::scoped_lock lock(output_mutex);
        std::cout << "[FETCH] (" << completed_count.load(std::memory_order_relaxed) << "/"
                  << total_count << ") Downloading " << progress.label << "...\n"
                  << std::flush;
    }

    const int max_attempts = std::max(0, options.download_retries) + 1;
    std::size_t user_agent_index = 0;
    TransferResult result;
    for (int attempt = 1; attempt <= max_attempts; ++attempt)
    {
        const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                       curl_easy_cleanup);
        if (!curl)
        {
            end_progress_line(progress);
            throw std::runtime_error("Unable to allocate curl transfer handle.");
        }
        result = perform_transfer(curl.get(), url, part_path, options,
                                  kDownloadUserAgents.at(user_agent_index), progress);
        if (result.error.empty())
        {
            report_download_complete(progress, result.size);
            return result.served_url;
        }
        const bool redirected = result.served_url != url;
        if (attempt >= max_attempts ||
            !is_retryable_curl_error(result.code, result.http_code, redirected))
            break;

        const long long delay = retry_delay_seconds(curl.get(), attempt, result.http_code);
        user_agent_index = next_user_agent(user_agent_index, result.http_code);
        announce_retry(progress, result, redirected, delay,
                       "(attempt " + std::to_string(attempt) + "/" + std::to_string(max_attempts) +
                           "), using " + std::string(user_agent_profile(user_agent_index)) +
                           " User-Agent");
        if (!sleep_unless_stopped(delay))
        {
            result.error = "stopped by request";
            break;
        }
    }

    end_progress_line(progress);
    std::error_code remove_error;
    std::filesystem::remove(part_path, remove_error);
    if (result.served_url != url)
        result.error.append(" (served by ").append(result.served_url).append(")");
    throw std::runtime_error("Unable to download " + artifact.filename + ": " + result.error + ".");
}

/// @brief Normalizes a package or archive name for primary-source matching.
///
/// @param name Name, XML ID, node ID, or archive stem to normalize.
/// @return Lowercase alphanumeric-only package name.
/// @throws None.
std::string normalize_primary_name(std::string_view name)
{
    std::string normalized;
    for (const unsigned char character : name)
    {
        if (std::isalnum(character) != 0)
            normalized.push_back(static_cast<char>(std::tolower(character)));
    }
    return normalized;
}
} // namespace

namespace detail
{
/// @brief Converts a string to lowercase using unsigned-character-safe classification.
///
/// @param value String to normalize.
/// @return Lowercase copy of the input.
std::string lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

/// @brief Selects the archive most likely to contain the package source tree.
///
/// @param node Package node whose primary source is being selected.
/// @param artifacts Non-patch archive candidates in package order.
/// @return Pointer to the best matching archive, or the first archive when no name matches.
/// @throws None.
const core::SourceArtifact *
select_primary_archive(const core::PackageNode &node,
                       const std::vector<core::SourceArtifact> &artifacts)
{
    const core::SourceArtifact *fallback = nullptr;
    const std::string xml_name = normalize_primary_name(node.xml_id);
    const std::string package_name = normalize_primary_name(node.name);
    const std::string node_name = normalize_primary_name(
        node.node_id.find(':') == std::string::npos
            ? node.node_id
            : std::string_view(node.node_id).substr(node.node_id.find(':') + 1));

    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (artifact.is_patch || !detail::is_archive_filename(artifact.filename))
            continue;
        if (fallback == nullptr)
            fallback = &artifact;

        const std::string stem = normalize_primary_name(detail::archive_stem(artifact.filename));
        if (!xml_name.empty() && stem == xml_name)
            return &artifact;
    }
    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (artifact.is_patch || !detail::is_archive_filename(artifact.filename))
            continue;
        const std::string stem = normalize_primary_name(detail::archive_stem(artifact.filename));
        for (const std::string &candidate : {xml_name, node_name, package_name})
        {
            if (!candidate.empty() && (stem.find(candidate) == 0 || candidate.find(stem) == 0))
                return &artifact;
        }
    }
    return fallback;
}

namespace
{
/// @brief Source artifacts of one package grouped by their file name.
using ArtifactReferences = std::map<std::string, std::vector<const core::SourceArtifact *>>;

/// @brief Shared state of one package's parallel source downloads.
class DownloadBatch
{
public:
    /// @brief Starts a batch with no finished downloads.
    /// @param batch_node Package whose sources are downloaded.
    /// @param batch_options Build options with mirrors, cache, and retries.
    /// @param batch_references Artifacts keyed by file name.
    /// @param batch_total Number of downloads in the batch.
    /// @throws None.
    DownloadBatch(const core::PackageNode &batch_node, const BuildOptions &batch_options,
                  const ArtifactReferences &batch_references, std::size_t batch_total)
        : node(batch_node)
        , options(batch_options)
        , references(batch_references)
        , total(batch_total)
    {
    }

    const core::PackageNode &node;
    const BuildOptions &options;
    const ArtifactReferences &references;
    std::size_t total;
    std::mutex output_mutex;
    std::atomic_size_t completed{0};
};

/// @brief Groups a package's artifacts by file name and rejects unsafe names.
///
/// @param node Package whose artifacts are grouped.
/// @return Artifacts with a file name, keyed by that name.
/// @throws std::runtime_error If a file name contains `..` or `/`.
ArtifactReferences collect_artifact_references(const core::PackageNode &node)
{
    ArtifactReferences references;
    for (const core::SourceArtifact &artifact : node.artifacts)
    {
        if (artifact.filename.empty())
            continue;
        if (artifact.filename.find("..") != std::string::npos ||
            artifact.filename.find('/') != std::string::npos)
            throw std::runtime_error("Unsafe source artifact filename: " + artifact.filename);
        references[artifact.filename].push_back(&artifact);
    }
    return references;
}

/// @brief Deletes an unusable source or cache file.
///
/// @param path File to delete.
/// @param what Description used in the error, such as "cached source".
/// @throws std::runtime_error If the file cannot be removed.
void remove_unusable_file(const std::filesystem::path &path, std::string_view what)
{
    std::error_code remove_error;
    std::filesystem::remove_all(path, remove_error);
    if (remove_error)
        throw std::runtime_error("Unable to remove invalid " + std::string(what) + " " +
                                 path.string() + ": " + remove_error.message());
}

/// @brief Keeps a usable file already in the sources directory, or drops a bad one.
///
/// @details A bad file is deleted only when a download URL can replace it; a file
/// placed by hand without a URL is kept and the package fails.
///
/// @param filename Artifact file name.
/// @param references Artifacts sharing the file name.
/// @param options Build options naming the sources directory.
/// @return True when the existing file is usable.
/// @throws std::runtime_error If the entry is not a regular file, cannot be removed, or is
/// unusable without a download URL.
bool keep_existing_source(const std::string &filename,
                          const std::vector<const core::SourceArtifact *> &references,
                          const BuildOptions &options)
{
    const std::filesystem::path destination = options.sources_dir / filename;
    if (!std::filesystem::exists(destination))
        return false;
    if (!std::filesystem::is_regular_file(destination))
        throw std::runtime_error("Source artifact is not a regular file: " + destination.string());
    const std::string problem = source_file_problem(references, destination);
    if (problem.empty())
        return true;
    if (std::ranges::none_of(references, [](const core::SourceArtifact *artifact)
                             { return !artifact->url.empty(); }))
        throw std::runtime_error("Unusable source " + filename + " (" + problem +
                                 ") and no download URL to fetch it again");
    remove_unusable_file(destination, "source");
    std::cout << "[SOURCE] Removed unusable " << filename << " (" << problem
              << "); fetching it again\n"
              << std::flush;
    return false;
}

/// @brief Copies a usable `source_cache_dir` entry into the sources directory.
///
/// @param filename Artifact file name.
/// @param references Artifacts sharing the file name.
/// @param options Build options naming both directories.
/// @return True when the prefetched copy was used.
/// @throws std::runtime_error If copying fails.
bool use_prefetched_source(const std::string &filename,
                           const std::vector<const core::SourceArtifact *> &references,
                           const BuildOptions &options)
{
    if (options.source_cache_dir.empty())
        return false;
    const std::filesystem::path prefetched_path = options.source_cache_dir / filename;
    std::error_code prefetched_error;
    if (!std::filesystem::is_regular_file(prefetched_path, prefetched_error) || prefetched_error)
        return false;
    const std::string problem = source_file_problem(references, prefetched_path);
    if (!problem.empty())
    {
        std::cout << "[CACHE] Ignoring unusable prefetched " << filename << " (" << problem << ")\n"
                  << std::flush;
        return false;
    }
    const std::filesystem::path destination = options.sources_dir / filename;
    copy_file_atomically(prefetched_path, destination, destination.string() + ".part");
    std::cout << "[CACHE] Using prefetched " << filename << '\n' << std::flush;
    return true;
}

/// @brief Copies a usable download-cache entry in, or deletes an unusable one.
///
/// @param filename Artifact file name.
/// @param references Artifacts sharing the file name.
/// @param options Build options naming the cache and sources directories.
/// @return True when the cached copy was used.
/// @throws std::runtime_error If the cache entry cannot be inspected, removed, or copied.
bool use_cached_source(const std::string &filename,
                       const std::vector<const core::SourceArtifact *> &references,
                       const BuildOptions &options)
{
    if (options.cache_dir.empty())
        return false;
    const std::filesystem::path cache_path = options.cache_dir / filename;
    std::error_code status_error;
    const auto status = std::filesystem::symlink_status(cache_path, status_error);
    if (status_error && status_error != std::errc::no_such_file_or_directory)
        throw std::runtime_error("Unable to inspect cached source " + cache_path.string() + ": " +
                                 status_error.message());
    if (status_error || status.type() == std::filesystem::file_type::not_found)
        return false;

    std::error_code regular_error;
    std::string problem;
    if (!std::filesystem::is_regular_file(cache_path, regular_error))
        problem = regular_error ? regular_error.message() : "cached entry is not a regular file";
    else
        problem = source_file_problem(references, cache_path);
    if (!problem.empty())
    {
        remove_unusable_file(cache_path, "cached source");
        std::cout << "[CACHE] Invalid cached " << filename << " (" << problem
                  << "); downloading fresh\n"
                  << std::flush;
        return false;
    }
    const std::filesystem::path destination = options.sources_dir / filename;
    copy_file_atomically(cache_path, destination, destination.string() + ".part");
    std::cout << "[CACHE] Using cached " << filename << "\n" << std::flush;
    return true;
}

/// @brief Outcome of one download from one candidate URL.
struct CandidateOutcome
{
    /// @brief URL that served the file after redirects; the candidate when unknown.
    std::string served_url;
    /// @brief Why the file is unusable; empty when it is usable.
    std::string problem;
};

/// @brief Downloads an artifact from one URL and checks the file.
///
/// @param batch Shared download state of the package.
/// @param references Artifacts naming the file, with their checksums.
/// @param url Candidate URL.
/// @param part_path Temporary download path.
/// @return Where the file came from and what is wrong with it, if anything.
/// @throws None; download failures become the outcome's problem.
CandidateOutcome download_candidate(DownloadBatch &batch,
                                    const std::vector<const core::SourceArtifact *> &references,
                                    const std::string &url, const std::filesystem::path &part_path)
{
    const core::SourceArtifact &source = **std::ranges::find_if(
        references, [](const core::SourceArtifact *artifact) { return !artifact->url.empty(); });
    CandidateOutcome outcome{.served_url = url, .problem = {}};
    if (!is_downloadable_url(url, batch.options.allow_file_urls))
    {
        outcome.problem = "not an http://, https://, or ftp:// URL";
        return outcome;
    }
    try
    {
        outcome.served_url =
            download_artifact(batch.node, source, url, part_path, batch.output_mutex,
                              batch.completed, batch.total, batch.options);
        outcome.problem = source_file_problem(references, part_path);
    }
    catch (const std::runtime_error &error)
    {
        outcome.problem = error.what();
    }
    return outcome;
}

/// @brief Copies a usable download into the cache and moves it into the sources directory.
///
/// @param batch Shared download state of the package.
/// @param filename Artifact file name.
/// @param part_path Checked temporary download.
/// @throws std::runtime_error If the file cannot be renamed into place.
void place_download(const DownloadBatch &batch, const std::string &filename,
                    const std::filesystem::path &part_path)
{
    if (!batch.options.cache_dir.empty())
    {
        const std::filesystem::path cache_path = batch.options.cache_dir / filename;
        copy_file_atomically(part_path, cache_path, unique_cache_temporary_path(cache_path));
    }
    std::error_code rename_error;
    std::filesystem::rename(part_path, batch.options.sources_dir / filename, rename_error);
    if (rename_error)
        throw std::runtime_error("Unable to place downloaded source " + filename + ": " +
                                 rename_error.message());
}

/// @brief Tries every candidate URL once, in order, until one gives a usable file.
///
/// @details A redirected request that delivers a bad file (wrong checksum, empty)
/// is asked again, up to `download_retries` times: the redirector picks another
/// mirror for the next request.
///
/// @param batch Shared download state of the package.
/// @param filename Artifact file name.
/// @param urls Candidate URLs, mirrors first.
/// @param failures Receives "url: problem" for each candidate that failed.
/// @return True when the file was placed in the sources directory.
/// @throws std::runtime_error If a usable file cannot be placed.
bool try_candidate_urls(DownloadBatch &batch, const std::string &filename,
                        const std::vector<std::string> &urls, std::string &failures)
{
    const auto &references = batch.references.at(filename);
    const std::filesystem::path part_path =
        (batch.options.sources_dir / filename).string() + ".part";
    for (const std::string &url : urls)
    {
        CandidateOutcome outcome;
        for (int attempt = 0;; ++attempt)
        {
            outcome = download_candidate(batch, references, url, part_path);
            if (outcome.problem.empty())
            {
                place_download(batch, filename, part_path);
                return true;
            }
            std::error_code remove_error;
            std::filesystem::remove(part_path, remove_error);
            if (outcome.served_url == url || attempt >= batch.options.download_retries)
                break;
            const std::scoped_lock lock(batch.output_mutex);
            std::cout << "[FETCH] " << filename << " from mirror " << outcome.served_url
                      << " is unusable (" << outcome.problem << "); asking " << url
                      << " for another mirror\n"
                      << std::flush;
        }
        // A failed transfer keeps the candidate URL; its error names the mirror already.
        if (outcome.served_url != url)
            outcome.problem.append(" (served by ").append(outcome.served_url).append(")");
        failures.append(failures.empty() ? "" : "; ")
            .append(url)
            .append(": ")
            .append(outcome.problem);
        if (&url != &urls.back())
        {
            const std::scoped_lock lock(batch.output_mutex);
            std::cout << "[FETCH] " << filename << " from " << url << " is unusable ("
                      << outcome.problem << "); trying the next URL\n"
                      << std::flush;
        }
    }
    return false;
}

/// @brief Downloads one artifact, trying each mirror and then upstream until a file is usable.
///
/// @details A transfer that fails, delivers an empty body, or fails its checksum
/// moves on to the next candidate URL. When every URL failed and one of them is
/// HTTP(S), all of them are tried again after `download_round_wait` seconds and
/// once more after three times that, so a server or mirror outage of a few
/// minutes does not fail the build. The usable file is copied into the download
/// cache and renamed into the sources directory.
///
/// @param batch Shared download state of the package.
/// @param filename Artifact file name.
/// @throws std::runtime_error Naming every candidate's failure in the last round when none was
///         usable.
void fetch_missing_artifact(DownloadBatch &batch, const std::string &filename)
{
    const auto &references = batch.references.at(filename);
    const auto source = std::ranges::find_if(references, [](const core::SourceArtifact *artifact)
                                             { return !artifact->url.empty(); });
    if (source == references.end())
        throw std::runtime_error("Missing source file with no download URL: " + filename);
    const std::vector<std::string> urls =
        resolve_artifact_urls((*source)->url, batch.options.mirrors);
    const bool network =
        std::ranges::any_of(urls, [](const std::string &url)
                            { return url.starts_with("http://") || url.starts_with("https://"); });
    const int rounds = network && batch.options.download_retries > 0 ? 3 : 1;
    std::string failures;
    for (int round = 1;; ++round)
    {
        failures.clear();
        if (try_candidate_urls(batch, filename, urls, failures))
            return;
        if (round >= rounds)
            break;
        const long wait = std::max(0L, batch.options.download_round_wait) * (round == 1 ? 1 : 3);
        {
            const std::scoped_lock lock(batch.output_mutex);
            std::cout << "[FETCH] No URL gave a usable " << filename
                      << "; trying them all again in " << wait << "s (round " << round + 1 << "/"
                      << rounds << ")\n"
                      << std::flush;
        }
        if (!sleep_unless_stopped(wait))
            break;
    }
    throw std::runtime_error("No usable download for " + filename + " (" + failures + ").");
}

/// @brief Downloads the missing artifacts with up to four parallel workers.
///
/// @param batch Shared download state of the package.
/// @param missing File names to download.
/// @throws The first worker failure, after removing every partial download.
void run_download_batch(DownloadBatch &batch, const std::vector<std::string> &missing)
{
    std::atomic_size_t next_artifact{0};
    std::mutex failure_mutex;
    std::exception_ptr download_failure;
    const auto worker = [&]
    {
        while (true)
        {
            {
                const std::scoped_lock lock(failure_mutex);
                if (download_failure)
                    return;
            }
            const std::size_t index = next_artifact.fetch_add(1);
            if (index >= missing.size())
                return;
            try
            {
                fetch_missing_artifact(batch, missing[index]);
            }
            catch (...)
            {
                const std::scoped_lock lock(failure_mutex);
                if (!download_failure)
                    download_failure = std::current_exception();
                return;
            }
        }
    };
    std::vector<std::thread> workers;
    const std::size_t worker_count = std::min(kMaxPackageDownloadWorkers, missing.size());
    workers.reserve(worker_count);
    for (std::size_t worker_index = 0; worker_index < worker_count; ++worker_index)
        workers.emplace_back(worker);
    for (std::thread &thread : workers)
        thread.join();
    if (!download_failure)
        return;
    for (const std::string &filename : missing)
    {
        std::error_code remove_error;
        std::filesystem::remove(batch.options.sources_dir / (filename + ".part"), remove_error);
    }
    std::rethrow_exception(download_failure);
}
} // namespace

/// @brief Verifies, restores, or downloads only the artifacts needed by one package.
///
/// Usable files already in the sources directory are kept; unusable ones (empty
/// or checksum-invalid) are deleted and fetched again. Usable `source_cache_dir`
/// entries are copied in before the persistent download cache is consulted, and
/// unusable download-cache entries are deleted. Remaining artifacts are fetched
/// concurrently; each tries mirror prefixes from `BuildOptions::mirrors` first
/// and falls back to the recorded upstream URL, and an empty or checksum-invalid
/// download moves on to the next URL.
///
/// @param node Package whose source artifacts must be prepared before sandbox execution.
/// @param options Normalized source, cache, and mirror settings for this build.
/// @return None.
/// @throws std::runtime_error If filenames are unsafe, no candidate URL gives a
/// usable file, or source preparation fails.
void prepare_node_artifacts(const core::PackageNode &node, const BuildOptions &options)
{
    const ArtifactReferences references = collect_artifact_references(node);
    std::vector<std::string> missing_artifacts;
    for (const auto &[filename, group] : references)
    {
        if (keep_existing_source(filename, group, options) ||
            use_prefetched_source(filename, group, options) ||
            use_cached_source(filename, group, options))
            continue;
        if (std::ranges::none_of(group, [](const core::SourceArtifact *artifact)
                                 { return !artifact->url.empty(); }))
            throw std::runtime_error("Missing source file with no download URL: " + filename);
        missing_artifacts.push_back(filename);
        const std::filesystem::path part_path = options.sources_dir / (filename + ".part");
        std::error_code remove_error;
        std::filesystem::remove(part_path, remove_error);
        if (remove_error)
            throw std::runtime_error("Unable to remove stale download " + part_path.string() +
                                     ": " + remove_error.message());
    }
    if (missing_artifacts.empty())
        return;
    ensure_curl_initialized();
    DownloadBatch batch{node, options, references, missing_artifacts.size()};
    run_download_batch(batch, missing_artifacts);
}
} // namespace detail

} // namespace alfs::runner
