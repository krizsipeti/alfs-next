#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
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

void verify_artifact_checksum(const core::SourceArtifact &artifact,
                              const std::filesystem::path &path)
{
    if (artifact.checksum.empty())
        return;
    const std::string actual = file_digest(path, artifact.hash_algo);
    if (detail::lowercase(actual) != detail::lowercase(artifact.checksum))
        throw std::runtime_error("Checksum mismatch for " + artifact.filename + ": expected " +
                                 artifact.checksum + ", got " + actual + ".");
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

/// @brief Tests whether a filename is a supported binary archive format.
///
/// @param filename Artifact filename to inspect.
/// @return True when the filename uses a recognized archive suffix.
/// @throws None.
bool is_binary_archive_filename(std::string_view filename)
{
    std::string lowercase_filename(filename);
    std::transform(lowercase_filename.begin(), lowercase_filename.end(), lowercase_filename.begin(),
                   [](unsigned char character)
                   { return static_cast<char>(std::tolower(character)); });
    return lowercase_filename.ends_with(".tar.xz") || lowercase_filename.ends_with(".tar.gz") ||
           lowercase_filename.ends_with(".tar.bz2") || lowercase_filename.ends_with(".tar.zst") ||
           lowercase_filename.ends_with(".tgz") || lowercase_filename.ends_with(".tar") ||
           lowercase_filename.ends_with(".zip");
}

/// @brief Detects an HTML landing page at the start of a downloaded file.
///
/// @param path Downloaded artifact path to inspect.
/// @return True when the first 512 bytes begin with an HTML document tag.
/// @throws std::runtime_error If the artifact cannot be opened or read.
bool has_html_document_prefix(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        throw std::runtime_error("Unable to inspect downloaded archive " + path.string() + ".");
    }

    std::array<char, 512> bytes{};
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (input.bad())
    {
        throw std::runtime_error("Unable to read downloaded archive " + path.string() + ".");
    }

    const std::size_t length = static_cast<std::size_t>(input.gcount());
    std::size_t first = 0;
    while (first < length && std::isspace(static_cast<unsigned char>(bytes[first])) != 0)
    {
        ++first;
    }
    std::string prefix(bytes.data() + first, length - first);
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char character)
                   { return static_cast<char>(std::tolower(character)); });
    return prefix.starts_with("<!doctype html") || prefix.starts_with("<html");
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
/// @return Zero to continue the transfer.
/// @throws None.
int curl_progress_callback(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                           curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
{
    auto *state = static_cast<DownloadProgressState *>(clientp);
    log_download_progress(*state, dltotal, dlnow);
    render_download_progress(*state, dltotal, dlnow);
    return 0;
}

/// @brief Determines whether a curl or HTTP failure is safe to retry.
///
/// @param code Curl result for the completed transfer.
/// @param http_code HTTP response code, or zero when unavailable.
/// @return True for rate limits, access challenges, server errors, and transient
/// transport failures.
/// @throws None.
bool is_retryable_curl_error(CURLcode code, long http_code)
{
    if (code == CURLE_HTTP_RETURNED_ERROR)
        return http_code == 403 || http_code == 408 || http_code == 429 ||
               (http_code >= 500 && http_code <= 599);
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
           code == CURLE_PARTIAL_FILE || code == CURLE_OPERATION_TIMEDOUT ||
           code == CURLE_SSL_CONNECT_ERROR || code == CURLE_GOT_NOTHING ||
           code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR;
}

void ensure_curl_initialized()
{
    ensure_libcurl_initialized();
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
/// @return None.
/// @throws std::runtime_error If the transfer or temporary-file operation fails.
void download_artifact(const core::PackageNode &node, const core::SourceArtifact &artifact,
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
        std::lock_guard lock(output_mutex);
        const size_t completed = completed_count.load(std::memory_order_relaxed);
        std::cout << "[FETCH] (" << completed << "/" << total_count << ") Downloading "
                  << progress.label << "...\n"
                  << std::flush;
    }

    const int max_attempts = std::max(0, options.download_retries) + 1;
    // Waits before the 1st, 2nd, ... retry; later retries reuse the last wait.
    static constexpr std::array<long long, 4> retry_backoff_seconds{2, 5, 12, 25};
    static constexpr std::array<std::string_view, 4> user_agents = {
        "Wget/1.21.4", "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) Gecko/20100101 Firefox/136.0",
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36",
        "curl/8.12.1"};
    std::size_t user_agent_index = 0;
    CURLcode last_code = CURLE_OK;
    long last_http_code = 0;
    std::string last_error;

    for (int attempt = 1; attempt <= max_attempts; ++attempt)
    {
        std::ofstream output(part_path, std::ios::binary | std::ios::trunc);
        if (!output)
        {
            if (progress.rendered_any)
            {
                std::lock_guard lock(output_mutex);
                std::cout << '\n';
            }
            throw std::runtime_error("Unable to open temporary download file " +
                                     part_path.string() + ".");
        }

        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
        if (!curl)
        {
            if (progress.rendered_any)
            {
                std::lock_guard lock(output_mutex);
                std::cout << '\n';
            }
            throw std::runtime_error("Unable to allocate curl transfer handle.");
        }

        std::array<char, CURL_ERROR_SIZE> error_buffer{};
        progress.last_percent = -1;
        progress.last_dlnow = -1;

        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, options.download_timeout);
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 45L);
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 900L);
        curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, user_agents[user_agent_index].data());
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, curl_write_callback);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &output);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, curl_progress_callback);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &progress);
        curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, error_buffer.data());

        progress.last_live_log = std::chrono::steady_clock::now();
        last_code = curl_easy_perform(curl.get());
        last_http_code = 0;
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &last_http_code);
        output.close();
        const bool html_landing_page = last_code == CURLE_OK && output &&
                                       is_binary_archive_filename(artifact.filename) &&
                                       has_html_document_prefix(part_path);
        if (html_landing_page)
        {
            last_code = CURLE_HTTP_RETURNED_ERROR;
            last_http_code = 403;
            last_error = "server returned an HTML challenge or landing page instead of an archive";
        }

        if (last_code == CURLE_OK && output)
        {
            std::error_code size_error;
            const auto final_size = std::filesystem::file_size(part_path, size_error);
            if (size_error)
            {
                if (progress.rendered_any)
                {
                    std::lock_guard lock(output_mutex);
                    std::cout << '\n';
                }
                throw std::runtime_error("Unable to inspect downloaded source file " +
                                         part_path.string() + ": " + size_error.message());
            }
            if (progress.is_tty)
            {
                std::lock_guard lock(output_mutex);
                const size_t completed =
                    completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                std::cout << "\r\033[K";
                std::cout << "[FETCH] (" << completed << "/" << total_count << ") "
                          << progress.label << ": 100% (" << format_byte_size(final_size) << ")\n"
                          << std::flush;
            }
            else
            {
                std::lock_guard lock(output_mutex);
                const size_t completed =
                    completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                std::cout << "[FETCH] (" << completed << "/" << total_count << ") "
                          << progress.label << ": 100% (" << format_byte_size(final_size) << ")\n"
                          << std::flush;
            }
            return;
        }

        if (!html_landing_page)
        {
            if (last_code == CURLE_OK && !output)
                last_error = "Failed while writing downloaded file " + part_path.string();
            else if (error_buffer[0] != '\0')
                last_error = error_buffer.data();
            else
                last_error = curl_easy_strerror(last_code);
        }

        if (attempt < max_attempts && is_retryable_curl_error(last_code, last_http_code))
        {
            long long retry_delay = retry_backoff_seconds[std::min(
                static_cast<std::size_t>(attempt - 1), retry_backoff_seconds.size() - 1)];
            if (last_http_code == 429 || last_http_code == 503)
            {
                curl_off_t retry_after = 0;
                if (curl_easy_getinfo(curl.get(), CURLINFO_RETRY_AFTER, &retry_after) == CURLE_OK &&
                    retry_after > 0)
                {
                    const long long bounded_retry_after =
                        std::clamp<long long>(static_cast<long long>(retry_after), 1LL, 60LL);
                    retry_delay = std::max(retry_delay, bounded_retry_after);
                }
            }

            if (last_http_code == 403 || last_http_code == 429)
            {
                if (user_agent_index == 0)
                {
                    user_agent_index = 1;
                }
                else if (user_agent_index == 1)
                {
                    user_agent_index = 2;
                }
                else
                {
                    user_agent_index = 1;
                }
            }
            else
            {
                user_agent_index = (user_agent_index + 1) % user_agents.size();
            }

            const std::string_view user_agent_profile =
                user_agent_index == 1 || user_agent_index == 2
                    ? "browser"
                    : (user_agent_index == 0 ? "Wget" : "curl");
            const std::string retry_reason =
                last_http_code > 0 ? "HTTP " + std::to_string(last_http_code) : last_error;
            {
                std::lock_guard lock(output_mutex);
                std::cout << "[FETCH] Retrying " << artifact.filename << " after " << retry_reason
                          << " in " << retry_delay << "s (attempt " << attempt << "/"
                          << max_attempts << "), using " << user_agent_profile << " User-Agent...\n"
                          << std::flush;
            }
            std::this_thread::sleep_for(std::chrono::seconds(retry_delay));
            continue;
        }
        break;
    }

    if (progress.rendered_any)
    {
        std::lock_guard lock(output_mutex);
        std::cout << '\n';
    }

    std::error_code remove_error;
    std::filesystem::remove(part_path, remove_error);
    throw std::runtime_error("Unable to download " + artifact.filename + ": " + last_error + ".");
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

/// @brief Verifies, restores, or downloads only the artifacts needed by one package.
///
/// Existing files are checksum-verified, verified `source_cache_dir` entries are
/// copied in before the persistent download cache is consulted, and remaining
/// artifacts are fetched concurrently. Each download tries mirror prefixes from
/// `BuildOptions::mirrors` first and falls back to the recorded upstream URL.
///
/// @param node Package whose source artifacts must be prepared before sandbox execution.
/// @param options Normalized source, cache, and mirror settings for this build.
/// @return None.
/// @throws std::runtime_error If filenames are unsafe, checksums fail, or source
/// preparation fails.
void prepare_node_artifacts(const core::PackageNode &node, const BuildOptions &options)
{
    std::map<std::string, std::vector<const core::SourceArtifact *>> artifact_references;
    for (const core::SourceArtifact &artifact : node.artifacts)
    {
        if (artifact.filename.empty())
        {
            continue;
        }
        if (artifact.filename.find("..") != std::string::npos ||
            artifact.filename.find('/') != std::string::npos)
        {
            throw std::runtime_error("Unsafe source artifact filename: " + artifact.filename);
        }
        artifact_references[artifact.filename].push_back(&artifact);
    }

    std::vector<std::string> missing_artifacts;
    for (const auto &[filename, references] : artifact_references)
    {
        const std::filesystem::path destination = options.sources_dir / filename;
        if (std::filesystem::exists(destination))
        {
            if (!std::filesystem::is_regular_file(destination))
            {
                throw std::runtime_error("Source artifact is not a regular file: " +
                                         destination.string());
            }
            for (const core::SourceArtifact *artifact : references)
            {
                verify_artifact_checksum(*artifact, destination);
            }
            continue;
        }

        if (!options.source_cache_dir.empty())
        {
            const std::filesystem::path prefetched_path = options.source_cache_dir / filename;
            std::error_code prefetched_error;
            const bool prefetched_exists =
                std::filesystem::is_regular_file(prefetched_path, prefetched_error) &&
                !prefetched_error;
            if (prefetched_exists)
            {
                std::string invalid_reason;
                try
                {
                    for (const core::SourceArtifact *artifact : references)
                    {
                        verify_artifact_checksum(*artifact, prefetched_path);
                    }
                }
                catch (const std::runtime_error &error)
                {
                    invalid_reason = error.what();
                }

                if (invalid_reason.empty())
                {
                    copy_file_atomically(prefetched_path, destination,
                                         destination.string() + ".part");
                    std::cout << "[CACHE] Using prefetched " << filename << '\n' << std::flush;
                    continue;
                }
                std::cout << "[CACHE] Ignoring checksum-invalid prefetched " << filename << " ("
                          << invalid_reason << ")\n"
                          << std::flush;
            }
        }

        if (!options.cache_dir.empty())
        {
            const std::filesystem::path cache_path = options.cache_dir / filename;
            std::error_code cache_status_error;
            const auto cache_status =
                std::filesystem::symlink_status(cache_path, cache_status_error);
            if (cache_status_error && cache_status_error != std::errc::no_such_file_or_directory)
            {
                throw std::runtime_error("Unable to inspect cached source " + cache_path.string() +
                                         ": " + cache_status_error.message());
            }

            const bool cache_entry_exists =
                !cache_status_error && cache_status.type() != std::filesystem::file_type::not_found;
            if (cache_entry_exists)
            {
                std::string invalid_reason;
                std::error_code regular_file_error;
                if (!std::filesystem::is_regular_file(cache_path, regular_file_error))
                {
                    invalid_reason = regular_file_error ? regular_file_error.message()
                                                        : "cached entry is not a regular file";
                }
                else
                {
                    try
                    {
                        for (const core::SourceArtifact *artifact : references)
                        {
                            verify_artifact_checksum(*artifact, cache_path);
                        }
                    }
                    catch (const std::runtime_error &error)
                    {
                        invalid_reason = error.what();
                    }
                }

                if (!invalid_reason.empty())
                {
                    std::error_code remove_error;
                    std::filesystem::remove_all(cache_path, remove_error);
                    if (remove_error)
                    {
                        throw std::runtime_error("Unable to remove invalid cached source " +
                                                 cache_path.string() + ": " +
                                                 remove_error.message());
                    }
                    std::cout << "[CACHE] Invalid cached " << filename << " (" << invalid_reason
                              << "); downloading fresh\n"
                              << std::flush;
                }
                else
                {
                    copy_file_atomically(cache_path, destination, destination.string() + ".part");
                    std::cout << "[CACHE] Using cached " << filename << "\n" << std::flush;
                    continue;
                }
            }
        }

        const auto source_reference = std::find_if(references.begin(), references.end(),
                                                   [](const core::SourceArtifact *artifact)
                                                   { return !artifact->url.empty(); });
        if (source_reference == references.end())
        {
            throw std::runtime_error("Missing source file with no download URL: " + filename);
        }

        missing_artifacts.push_back(filename);
        const std::filesystem::path part_path = destination.string() + ".part";
        std::error_code remove_error;
        std::filesystem::remove(part_path, remove_error);
        if (remove_error)
        {
            throw std::runtime_error("Unable to remove stale download " + part_path.string() +
                                     ": " + remove_error.message());
        }
    }

    if (missing_artifacts.empty())
    {
        return;
    }

    ensure_curl_initialized();
    std::atomic_size_t next_artifact{0};
    std::atomic_size_t completed_count{0};
    std::mutex download_output_mutex;
    std::mutex failure_mutex;
    std::exception_ptr download_failure;
    const size_t worker_count = std::min<size_t>(4, missing_artifacts.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (size_t worker_index = 0; worker_index < worker_count; ++worker_index)
    {
        workers.emplace_back(
            [&]
            {
                while (true)
                {
                    {
                        std::lock_guard lock(failure_mutex);
                        if (download_failure)
                        {
                            return;
                        }
                    }
                    const size_t index = next_artifact.fetch_add(1);
                    if (index >= missing_artifacts.size())
                    {
                        return;
                    }

                    const std::string &filename = missing_artifacts[index];
                    const auto &references = artifact_references.at(filename);
                    const auto source_reference =
                        std::find_if(references.begin(), references.end(),
                                     [](const core::SourceArtifact *artifact)
                                     { return !artifact->url.empty(); });
                    const std::filesystem::path destination = options.sources_dir / filename;
                    const std::filesystem::path part_path = destination.string() + ".part";
                    try
                    {
                        if (source_reference == references.end())
                        {
                            throw std::runtime_error("Missing source file with no download URL: " +
                                                     filename);
                        }
                        const std::vector<std::string> candidate_urls =
                            resolve_artifact_urls((*source_reference)->url, options.mirrors);
                        std::string last_candidate_error;
                        bool downloaded_any_candidate = false;
                        for (const std::string &candidate_url : candidate_urls)
                        {
                            try
                            {
                                download_artifact(node, **source_reference, candidate_url,
                                                  part_path, download_output_mutex, completed_count,
                                                  missing_artifacts.size(), options);
                                downloaded_any_candidate = true;
                                break;
                            }
                            catch (const std::runtime_error &candidate_error)
                            {
                                last_candidate_error = candidate_error.what();
                                std::error_code remove_error;
                                std::filesystem::remove(part_path, remove_error);
                                if (candidate_url != candidate_urls.back())
                                {
                                    std::lock_guard lock(download_output_mutex);
                                    std::cout << "[FETCH] Mirror failed for " << filename
                                              << "; retrying upstream URL\n"
                                              << std::flush;
                                }
                            }
                        }
                        if (!downloaded_any_candidate)
                        {
                            throw std::runtime_error(last_candidate_error.empty()
                                                         ? "Unable to download " + filename + "."
                                                         : last_candidate_error);
                        }
                        if (!std::filesystem::is_regular_file(part_path))
                        {
                            throw std::runtime_error(
                                "Download did not produce a regular source file: " +
                                part_path.string());
                        }
                        for (const core::SourceArtifact *artifact : references)
                        {
                            verify_artifact_checksum(*artifact, part_path);
                        }
                        if (!options.cache_dir.empty())
                        {
                            const std::filesystem::path cache_path = options.cache_dir / filename;
                            copy_file_atomically(part_path, cache_path,
                                                 unique_cache_temporary_path(cache_path));
                        }
                        std::error_code rename_error;
                        std::filesystem::rename(part_path, destination, rename_error);
                        if (rename_error)
                        {
                            throw std::runtime_error("Unable to place downloaded source " +
                                                     filename + ": " + rename_error.message());
                        }
                    }
                    catch (...)
                    {
                        std::error_code remove_error;
                        std::filesystem::remove(part_path, remove_error);
                        std::lock_guard lock(failure_mutex);
                        if (!download_failure)
                        {
                            download_failure = std::current_exception();
                        }
                        return;
                    }
                }
            });
    }
    for (std::thread &worker : workers)
    {
        worker.join();
    }

    if (download_failure)
    {
        for (const std::string &filename : missing_artifacts)
        {
            std::error_code remove_error;
            std::filesystem::remove(options.sources_dir / (filename + ".part"), remove_error);
        }
        std::rethrow_exception(download_failure);
    }
}
} // namespace detail

} // namespace alfs::runner
