#include "alfs/runner/FirmwareRefs.hpp"

#include "alfs/core/Subprocess.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace alfs::runner
{
namespace
{
/// @brief Seconds `git ls-remote` may run before it is stopped.
constexpr std::chrono::seconds kListTimeout{60};

/// @brief Tells whether a text is a full Git commit hash.
/// @param text Candidate.
/// @return True for 40 hexadecimal digits.
/// @throws None.
bool is_full_commit(std::string_view text)
{
    return text.size() == 40 &&
           std::ranges::all_of(text, [](unsigned char ch) { return std::isxdigit(ch) != 0; });
}

/// @brief Returns the configured revision of a repository.
/// @param firmware Settings.
/// @param repo Repository.
/// @return Mutable revision field.
/// @throws None.
std::string &revision_of(core::FirmwareSettings &firmware, FirmwareRepo repo)
{
    return repo == FirmwareRepo::IntelMicrocode ? firmware.intel_microcode_revision
                                                : firmware.revision;
}

/// @brief Finds the newest release already cached and verified.
/// @param repo Repository.
/// @param source_cache_dir Firmware cache root.
/// @return Newest `<cache>/firmware/<release>/` with a digest list, or nothing.
/// @throws None.
std::optional<std::string> newest_cached_release(FirmwareRepo repo,
                                                 const std::filesystem::path &source_cache_dir)
{
    if (source_cache_dir.empty())
        return std::nullopt;
    std::optional<std::string> newest;
    std::error_code error;
    for (std::filesystem::directory_iterator it(source_cache_dir / "firmware", error), end;
         !error && it != end; it.increment(error))
    {
        const std::string name = it->path().filename().string();
        std::error_code status_error;
        if (is_firmware_release(repo, name) &&
            std::filesystem::is_regular_file(it->path() / "SHA256SUMS", status_error) &&
            (!newest || name > *newest))
            newest = name;
    }
    return newest;
}

/// @brief Returns the fallback release of a repository.
/// @param repo Repository.
/// @return Built-in release tag.
/// @throws std::bad_alloc If the string cannot be allocated.
std::string fallback_release(FirmwareRepo repo)
{
    return std::string(repo == FirmwareRepo::IntelMicrocode ? core::kFallbackIntelMicrocodeRevision
                                                            : core::kFallbackFirmwareRevision);
}
} // namespace

std::string_view firmware_repo_url(FirmwareRepo repo)
{
    return repo == FirmwareRepo::IntelMicrocode
               ? "https://github.com/intel/Intel-Linux-Processor-Microcode-Data-Files.git"
               : "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git";
}

std::string_view firmware_repo_name(FirmwareRepo repo)
{
    return repo == FirmwareRepo::IntelMicrocode ? "Intel microcode" : "linux-firmware";
}

bool is_firmware_release(FirmwareRepo repo, std::string_view name)
{
    if (repo == FirmwareRepo::IntelMicrocode)
    {
        constexpr std::string_view kPrefix = "microcode-";
        if (!name.starts_with(kPrefix))
            return false;
        name.remove_prefix(kPrefix.size());
    }
    return name.size() == 8 &&
           std::ranges::all_of(name, [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

std::vector<FirmwareRef> parse_firmware_refs(std::string_view output)
{
    std::vector<FirmwareRef> refs;
    while (!output.empty())
    {
        const std::size_t end = output.find('\n');
        const std::string_view line = output.substr(0, end);
        output = end == std::string_view::npos ? std::string_view() : output.substr(end + 1);
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || !is_full_commit(line.substr(0, tab)))
            continue;
        const std::string commit(line.substr(0, tab));
        std::string_view ref = line.substr(tab + 1);
        bool tag = false;
        if (ref.starts_with("refs/heads/"))
            ref.remove_prefix(11);
        else if (ref.starts_with("refs/tags/"))
        {
            ref.remove_prefix(10);
            tag = true;
        }
        else
            continue;
        const bool peeled = tag && ref.ends_with("^{}");
        if (peeled)
            ref.remove_suffix(3);
        if (ref.empty())
            continue;
        const auto existing = std::ranges::find_if(
            refs, [&](const FirmwareRef &known) { return known.tag == tag && known.name == ref; });
        if (existing != refs.end())
        {
            if (peeled)
                existing->commit = commit;
            continue;
        }
        refs.push_back({std::string(ref), commit, tag});
    }
    return refs;
}

std::vector<FirmwareRef> list_firmware_refs(FirmwareRepo repo)
{
    core::SubprocessRequest request;
    request.argv = {"git", "ls-remote", "--heads", "--tags", std::string(firmware_repo_url(repo))};
    request.environment = {"GIT_TERMINAL_PROMPT=0", "GIT_ASKPASS=/bin/false", "LC_ALL=C"};
    request.timeout = kListTimeout;
    const core::SubprocessResult result = core::run_subprocess(request);
    if (!result.start_error.empty())
        throw std::runtime_error("Unable to run git to list " +
                                 std::string(firmware_repo_name(repo)) +
                                 " releases: " + result.start_error);
    if (result.timed_out || result.exit_code != 0)
        throw std::runtime_error("Unable to list " + std::string(firmware_repo_name(repo)) +
                                 " releases from " + std::string(firmware_repo_url(repo)) +
                                 (result.timed_out ? " (timed out)" : ""));
    return parse_firmware_refs(result.output);
}

std::vector<FirmwareRef> firmware_releases(FirmwareRepo repo, const std::vector<FirmwareRef> &refs)
{
    std::vector<FirmwareRef> releases;
    for (const FirmwareRef &ref : refs)
    {
        if (ref.tag && is_firmware_release(repo, ref.name))
            releases.push_back(ref);
    }
    // The names are dates of one width, so the text order is the date order.
    std::ranges::sort(releases, [](const FirmwareRef &left, const FirmwareRef &right)
                      { return left.name > right.name; });
    return releases;
}

std::string resolve_firmware_revision(FirmwareRepo repo, std::string_view configured,
                                      const std::vector<FirmwareRef> &refs)
{
    if (configured.empty())
    {
        const std::vector<FirmwareRef> releases = firmware_releases(repo, refs);
        if (releases.empty())
            throw std::runtime_error("No " + std::string(firmware_repo_name(repo)) +
                                     " release tag found at " +
                                     std::string(firmware_repo_url(repo)));
        return releases.front().name;
    }
    if (is_full_commit(configured))
        return std::string(configured);
    for (const FirmwareRef &ref : refs)
    {
        if (ref.tag && ref.name == configured)
            return ref.name;
    }
    for (const FirmwareRef &ref : refs)
    {
        if (!ref.tag && ref.name == configured)
            return ref.commit;
    }
    throw std::runtime_error("'" + std::string(configured) + "' is not a branch or tag of " +
                             std::string(firmware_repo_name(repo)) + " (" +
                             std::string(firmware_repo_url(repo)) +
                             "); pick another revision in [firmware]");
}

core::FirmwareSettings resolve_firmware_settings(const core::FirmwareSettings &firmware,
                                                 const std::vector<FirmwareRepo> &repos,
                                                 const std::filesystem::path &source_cache_dir,
                                                 const FirmwareRefLister &lister, bool offline)
{
    core::FirmwareSettings resolved = firmware;
    for (const FirmwareRepo repo : repos)
    {
        std::string &revision = revision_of(resolved, repo);
        const std::string configured = revision;
        const std::string name(firmware_repo_name(repo));
        if (offline)
        {
            // No release discovery without the network: a configured revision
            // stands as written; an empty one resolves the way a failed
            // listing does, from the cache or the built-in fallback.
            if (configured.empty())
            {
                const std::optional<std::string> cached =
                    newest_cached_release(repo, source_cache_dir);
                revision = cached ? *cached : fallback_release(repo);
            }
            std::cout << "[FIRMWARE] " << name << ' ' << revision << " (offline)\n" << std::flush;
            continue;
        }
        std::vector<FirmwareRef> refs;
        try
        {
            refs = lister ? lister(repo) : list_firmware_refs(repo);
        }
        catch (const std::exception &error)
        {
            if (configured.empty())
            {
                const std::optional<std::string> cached =
                    newest_cached_release(repo, source_cache_dir);
                revision = cached ? *cached : fallback_release(repo);
                std::cerr << "[FIRMWARE] Warning: " << error.what() << "; using " << name
                          << " release " << revision
                          << (cached ? " (the newest one in the cache)" : " (built-in fallback)")
                          << '\n';
            }
            else
            {
                std::cerr << "[FIRMWARE] Warning: " << error.what() << "; using " << name
                          << " revision " << configured << " as written\n";
            }
            continue;
        }
        revision = resolve_firmware_revision(repo, configured, refs);
        std::cout << "[FIRMWARE] " << name << ' '
                  << (configured.empty() ? "newest release " + revision
                      : configured == revision
                          ? revision
                          : std::format("{} at commit {}", configured, revision))
                  << '\n';
    }
    return resolved;
}
} // namespace alfs::runner
