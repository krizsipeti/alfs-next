#include "alfs/runner/KernelRelease.hpp"

#include "alfs/runner/HttpDownload.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>

namespace alfs::runner
{
namespace
{
/// @brief Formats the current time as an ISO-8601 UTC timestamp.
/// @return `YYYY-MM-DDTHH:MM:SSZ`.
/// @throws None.
std::string utc_now()
{
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    gmtime_r(&now, &utc);
    std::ostringstream text;
    text << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return text.str();
}
} // namespace

core::KernelLock resolve_kernel_lock(std::string_view request, const TextFetcher &fetch_text,
                                     const SizeProbe &size_of)
{
    core::KernelLock lock;
    lock.request = std::string(request);
    lock.version =
        core::is_explicit_kernel_version(request)
            ? std::string(request)
            : core::pick_kernel_version(fetch_text(std::string(core::kKernelReleasesUrl)), request);
    lock.url = core::kernel_tarball_url(lock.version);
    const std::string filename = "linux-" + lock.version + ".tar.xz";
    const std::optional<std::string> sha256 =
        core::find_sha256(fetch_text(core::kernel_sha256sums_url(lock.version)), filename);
    if (!sha256)
        throw std::runtime_error("kernel.org's " + core::kernel_sha256sums_url(lock.version) +
                                 " does not list " + filename);
    lock.sha256 = *sha256;
    if (size_of)
        lock.size_bytes = std::max(0LL, size_of(lock.url));
    lock.resolved_at = utc_now();
    return lock;
}

TextFetcher http_text_fetcher(long connect_timeout_seconds, int retries,
                              const std::string &github_api_base)
{
    return [connect_timeout_seconds, retries, github_api_base](const std::string &url)
    {
        // A private directory, so nobody can plant a symlink at the download path.
        std::string directory_template =
            (std::filesystem::temp_directory_path() / "alfs-next-fetch-XXXXXX").string();
        if (mkdtemp(directory_template.data()) == nullptr)
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        const std::filesystem::path directory = directory_template;
        const std::filesystem::path file = directory / "body";
        HttpDownloadOptions options;
        options.connect_timeout_seconds = connect_timeout_seconds;
        options.retries = retries;
        options.github_api_base = github_api_base;
        const HttpDownloadResult result = http_download(url, file, options);
        std::string body;
        if (result.ok)
        {
            std::ifstream input(file);
            body.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        }
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        if (!result.ok)
            throw std::runtime_error("Cannot download " + url + ": " + result.error);
        return body;
    };
}

} // namespace alfs::runner
