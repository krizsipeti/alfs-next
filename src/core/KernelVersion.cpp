#include "alfs/core/KernelVersion.hpp"

#include "alfs/core/Config.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace alfs::core
{
namespace
{
/// @brief Splits a dotted version into its numeric parts.
/// @param version `X.Y` or `X.Y.Z` (anything after a non-digit part, or a part too large
///        for a `long`, is ignored).
/// @return Numbers in order; empty when the version does not start with digits.
/// @throws None.
std::vector<long> version_numbers(std::string_view version)
{
    std::vector<long> numbers;
    std::size_t start = 0;
    while (start <= version.size())
    {
        const std::size_t end = std::min(version.find('.', start), version.size());
        const std::string_view part = version.substr(start, end - start);
        if (part.empty() ||
            !std::ranges::all_of(part, [](char ch) { return ch >= '0' && ch <= '9'; }))
            break;
        long number = 0;
        const auto [ptr, error] = std::from_chars(part.data(), part.data() + part.size(), number);
        if (error != std::errc{} || ptr != part.data() + part.size())
            break; // out of range
        numbers.push_back(number);
        start = end + 1;
    }
    return numbers;
}

/// @brief Returns the major version of `X.Y[.Z]`.
/// @param version Version text.
/// @return Text before the first dot.
/// @throws None.
std::string major_of(std::string_view version)
{
    return std::string(version.substr(0, version.find('.')));
}

/// @brief Picks the newest `longterm` release, preferring ones that are not end of life.
/// @param releases `releases` array of releases.json.
/// @return Version of the newest long-term release.
/// @throws std::runtime_error If the list has none.
std::string newest_longterm(const nlohmann::json &releases)
{
    std::optional<std::string> best;
    bool best_eol = true;
    for (const nlohmann::json &release : releases)
    {
        if (!release.is_object() || release.value("moniker", std::string()) != "longterm")
            continue;
        const std::string version = release.value("version", std::string());
        const bool eol = release.value("iseol", false);
        if (version_numbers(version).size() < 2)
            continue;
        const bool better = !best || (best_eol && !eol) ||
                            (best_eol == eol && version_numbers(version) > version_numbers(*best));
        if (better)
        {
            best = version;
            best_eol = eol;
        }
    }
    if (!best)
        throw std::runtime_error("kernel.org releases.json lists no longterm release");
    return *best;
}
} // namespace

bool is_valid_kernel_request(std::string_view request)
{
    return request == "book" || request == "latest" || request == "latest-lts" ||
           is_explicit_kernel_version(request);
}

bool is_explicit_kernel_version(std::string_view request)
{
    const std::vector<long> numbers = version_numbers(request);
    if (numbers.size() < 2 || numbers.size() > 3)
        return false;
    std::size_t digits = 0;
    for (const char ch : request)
        digits += ch >= '0' && ch <= '9' ? 1 : 0;
    // Only digits and the dots between the parts.
    return digits + numbers.size() - 1 == request.size();
}

std::string pick_kernel_version(std::string_view releases_json, std::string_view request)
{
    if (is_explicit_kernel_version(request))
        return std::string(request);
    const nlohmann::json document = nlohmann::json::parse(releases_json, nullptr, false);
    if (document.is_discarded() || !document.is_object())
        throw std::runtime_error("kernel.org releases.json is not valid JSON");
    std::string version;
    if (request == "latest")
    {
        const auto stable = document.find("latest_stable");
        if (stable != document.end() && stable->is_object())
            version = stable->value("version", std::string());
    }
    else if (request == "latest-lts")
    {
        const auto releases = document.find("releases");
        if (releases == document.end() || !releases->is_array())
            throw std::runtime_error("kernel.org releases.json has no releases list");
        version = newest_longterm(*releases);
    }
    if (!is_explicit_kernel_version(version))
        throw std::runtime_error("kernel.org releases.json names no usable version for '" +
                                 std::string(request) + "'");
    return version;
}

std::string kernel_tarball_url(std::string_view version)
{
    return "https://www.kernel.org/pub/linux/kernel/v" + major_of(version) + ".x/linux-" +
           std::string(version) + ".tar.xz";
}

std::string kernel_sha256sums_url(std::string_view version)
{
    return "https://www.kernel.org/pub/linux/kernel/v" + major_of(version) + ".x/sha256sums.asc";
}

std::optional<std::string> find_sha256(std::string_view listing, std::string_view filename)
{
    std::istringstream lines{std::string(listing)};
    std::string line;
    while (std::getline(lines, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream fields(line);
        std::string digest;
        std::string name;
        if (!(fields >> digest >> name))
            continue;
        if (!name.empty() && name.front() == '*')
            name.erase(0, 1);
        if (name != filename || digest.size() != 64 ||
            !std::ranges::all_of(digest, [](unsigned char ch) { return std::isxdigit(ch) != 0; }))
            continue;
        std::ranges::transform(digest, digest.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::tolower(ch)); });
        return digest;
    }
    return std::nullopt;
}

std::filesystem::path version_lock_path(const DistroConfig &config)
{
    return std::filesystem::path(config.config_dir) / kVersionLockFile;
}

std::optional<KernelLock> read_kernel_lock(const std::filesystem::path &path)
{
    std::ifstream input(path);
    if (!input)
        return std::nullopt;
    const std::string text((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
    if (document.is_discarded() || !document.is_object())
        throw std::runtime_error("Invalid version lock file " + path.string());
    const auto kernel = document.find("kernel");
    if (kernel == document.end())
        return std::nullopt;
    if (!kernel->is_object())
        throw std::runtime_error("Invalid kernel entry in " + path.string());
    KernelLock lock;
    lock.request = kernel->value("request", std::string());
    lock.version = kernel->value("version", std::string());
    lock.url = kernel->value("url", std::string());
    lock.sha256 = kernel->value("sha256", std::string());
    lock.size_bytes = kernel->value("size_bytes", 0LL);
    lock.resolved_at = kernel->value("resolved_at", std::string());
    if (!is_explicit_kernel_version(lock.version) || lock.sha256.size() != 64 || lock.url.empty())
        throw std::runtime_error("Incomplete kernel entry in " + path.string() +
                                 "; run alfs-builder fetch again");
    return lock;
}

void write_kernel_lock(const std::filesystem::path &path, const KernelLock &lock)
{
    nlohmann::json document = nlohmann::json::object();
    if (std::ifstream input(path); input)
    {
        nlohmann::json existing = nlohmann::json::parse(input, nullptr, false);
        if (!existing.is_discarded() && existing.is_object())
            document = std::move(existing);
    }
    document["version"] = 1;
    document["kernel"] = {{"request", lock.request},
                          {"version", lock.version},
                          {"url", lock.url},
                          {"sha256", lock.sha256},
                          {"size_bytes", lock.size_bytes},
                          {"resolved_at", lock.resolved_at}};
    const std::filesystem::path temporary = path.string() + ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        output << document.dump(2) << '\n';
        if (!output)
            throw std::runtime_error("Cannot write " + temporary.string());
    }
    std::filesystem::rename(temporary, path);
}

std::optional<KernelLock> matching_kernel_lock(const DistroConfig &config)
{
    if (config.kernel_version == "book")
        return std::nullopt;
    std::optional<KernelLock> lock = read_kernel_lock(version_lock_path(config));
    if (!lock)
        return std::nullopt;
    const bool matches = is_explicit_kernel_version(config.kernel_version)
                             ? lock->version == config.kernel_version
                             : lock->request == config.kernel_version;
    return matches ? lock : std::nullopt;
}

BookOverrides kernel_book_overrides(const KernelLock &lock, bool headers_follow)
{
    const std::vector<long> numbers = version_numbers(lock.version);
    BookOverrides overrides;
    overrides.entities = {
        {"linux-major-version", std::to_string(numbers.at(0))},
        {"linux-minor-version", std::to_string(numbers.at(1))},
        {"linux-majmin-version",
         std::to_string(numbers.at(0)) + "." + std::to_string(numbers.at(1))},
        {"linux-patch-version", numbers.size() > 2 ? std::to_string(numbers.at(2)) : ""},
        {"linux-version", lock.version},
        {"linux-url", lock.url},
        {"linux-md5", ""},
        {"linux-size", lock.size_bytes > 0 ? std::to_string((lock.size_bytes + 1023) / 1024) + " KB"
                                           : std::string("unknown")}};
    if (!headers_follow)
        overrides.book_value_pages.emplace_back("ch-tools-linux-headers");
    SourceArtifact tarball;
    tarball.url = lock.url;
    tarball.filename = lock.url.substr(lock.url.find_last_of('/') + 1);
    tarball.hash_algo = "sha256";
    tarball.checksum = lock.sha256;
    overrides.artifacts.push_back(std::move(tarball));
    return overrides;
}

} // namespace alfs::core
