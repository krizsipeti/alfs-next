#include "alfs/runner/SourceFetch.hpp"

#include "alfs/runner/HttpDownload.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace alfs::runner
{
namespace
{
/// @brief Gives the master server of a mirror redirector for a URL.
/// @param url Source URL.
/// @return The same file on the master server, or empty when @p url is not on a known redirector.
/// @throws None.
std::string redirector_master_url(std::string_view url)
{
    for (const std::string_view redirector :
         {"https://ftpmirror.gnu.org/", "http://ftpmirror.gnu.org/"})
    {
        if (url.starts_with(redirector))
            return "https://ftp.gnu.org/gnu/" + std::string(url.substr(redirector.size()));
    }
    return {};
}

/// @brief One fetch in progress: its file, settings, and callbacks.
struct FetchContext
{
    const std::string &filename;
    const ArtifactGroup &group;
    const std::filesystem::path &part_path;
    const SourceFetchOptions &options;
    const SourceFetchHooks &hooks;
    std::string_view tag;

    /// @brief Passes one message line to the log hook.
    void say(const std::string &text) const
    {
        if (hooks.log)
            hooks.log(std::string(tag) + " " + text);
    }

    /// @brief Tells whether the caller asked to stop.
    [[nodiscard]] bool stopping() const { return options.should_stop && options.should_stop(); }
};

/// @brief Outcome of one download from one candidate URL.
struct CandidateOutcome
{
    /// @brief URL that served a checked file; the candidate when the transfer failed.
    std::string served_url;
    /// @brief Why the file is unusable; empty when it is usable.
    std::string problem;
};

/// @brief Builds the transfer settings of one candidate download.
/// @param context The fetch.
/// @return Options with the content check, the hooks, and a retry message.
/// @throws None.
HttpDownloadOptions transfer_options(const FetchContext &context)
{
    HttpDownloadOptions transfer;
    transfer.connect_timeout_seconds = context.options.connect_timeout;
    transfer.retries = context.options.retries;
    transfer.content_name = context.filename;
    transfer.allow_file_url = context.options.allow_file_urls;
    transfer.should_stop = context.options.should_stop;
    transfer.on_progress = context.hooks.progress;
    transfer.on_retry = [&context](const DownloadRetry &retry)
    {
        std::string reason = retry.reason;
        if (retry.redirected)
            reason.append(" from ").append(retry.served_url);
        context.say("Retrying " + context.filename + " after " + reason + " in " +
                    std::to_string(retry.delay_seconds) + "s (attempt " +
                    std::to_string(retry.attempt) + "/" + std::to_string(retry.max_attempts) +
                    "), using " + std::string(retry.user_agent_profile) + " User-Agent...");
    };
    return transfer;
}

/// @brief Downloads the file from one URL and checks it against the group.
/// @param context The fetch.
/// @param url Candidate URL.
/// @return Where the file came from and what is wrong with it, if anything.
/// @throws std::runtime_error If the temporary file cannot be written.
CandidateOutcome download_candidate(const FetchContext &context, const std::string &url)
{
    CandidateOutcome outcome{.served_url = url, .problem = {}};
    if (!is_downloadable_url(url, context.options.allow_file_urls))
    {
        outcome.problem = "not an http://, https://, or ftp:// URL";
        return outcome;
    }
    if (context.hooks.attempt_started)
        context.hooks.attempt_started(url);
    const HttpDownloadResult result =
        http_download(url, context.part_path, transfer_options(context));
    if (!result.ok)
    {
        // A failed transfer keeps the candidate URL; its message names the mirror.
        outcome.problem = "Unable to download " + context.filename + ": " + result.error;
        if (result.served_url != url)
            outcome.problem.append(" (served by ").append(result.served_url).append(")");
        outcome.problem.push_back('.');
    }
    else
    {
        outcome.served_url = result.served_url;
        try
        {
            outcome.problem = source_file_problem(context.group, context.part_path);
        }
        catch (const std::runtime_error &error)
        {
            outcome.problem = error.what();
        }
    }
    if (context.hooks.attempt_finished)
        context.hooks.attempt_finished(outcome.problem.empty(), result.size);
    return outcome;
}

/// @brief Tries every candidate URL once, in order, until one gives a usable file.
///
/// @details A redirected request that delivers a bad file (wrong checksum,
/// empty) is asked again, up to `retries` times: the redirector picks another
/// mirror for the next request.
///
/// @param context The fetch.
/// @param urls Candidate URLs, mirrors first.
/// @param[out] result Served URL on success; "url: problem" for each failed candidate.
/// @return True when a usable file is at the temporary path.
/// @throws std::runtime_error If the temporary file cannot be written.
bool try_candidates(const FetchContext &context, const std::vector<std::string> &urls,
                    SourceFetchResult &result)
{
    for (const std::string &url : urls)
    {
        CandidateOutcome outcome;
        for (int attempt = 0;; ++attempt)
        {
            outcome = download_candidate(context, url);
            if (outcome.problem.empty())
            {
                result.served_url = outcome.served_url;
                return true;
            }
            std::error_code ignored;
            std::filesystem::remove(context.part_path, ignored);
            if (outcome.served_url == url || attempt >= context.options.retries ||
                context.stopping())
                break;
            context.say(context.filename + " from mirror " + outcome.served_url + " is unusable (" +
                        outcome.problem + "); asking " + url + " for another mirror");
        }
        if (outcome.served_url != url)
            outcome.problem.append(" (served by ").append(outcome.served_url).append(")");
        result.failures.append(result.failures.empty() ? "" : "; ")
            .append(url)
            .append(": ")
            .append(outcome.problem);
        if (context.stopping())
            return false;
        if (&url != &urls.back())
            context.say(context.filename + " from " + url + " is unusable (" + outcome.problem +
                        "); trying the next URL");
    }
    return false;
}

/// @brief Sleeps between rounds, waking early when a stop is requested.
/// @param context The fetch, for its stop predicate.
/// @param seconds Wait.
/// @return False when a stop was requested.
/// @throws None.
bool wait_for_round(const FetchContext &context, long seconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < until)
    {
        if (context.stopping())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return !context.stopping();
}
} // namespace

std::vector<std::string> resolve_artifact_urls(std::string_view original_url,
                                               const std::map<std::string, std::string> &mirrors)
{
    const std::string upstream(original_url);
    const std::string *best_prefix = nullptr;
    const std::string *best_replacement = nullptr;
    for (const auto &[prefix, replacement] : mirrors)
    {
        if (prefix.empty() || !original_url.starts_with(prefix))
            continue;
        if (best_prefix == nullptr || prefix.size() > best_prefix->size())
        {
            best_prefix = &prefix;
            best_replacement = &replacement;
        }
    }

    std::vector<std::string> candidates;
    if (best_prefix != nullptr)
    {
        std::string mirrored = *best_replacement;
        mirrored.append(original_url.substr(best_prefix->size()));
        if (mirrored != upstream)
            candidates.push_back(std::move(mirrored));
    }
    candidates.push_back(upstream);
    std::string master = redirector_master_url(original_url);
    if (!master.empty() && std::ranges::find(candidates, master) == candidates.end())
        candidates.push_back(std::move(master));
    return candidates;
}

SourceFetchResult fetch_source_file(const std::string &filename, const ArtifactGroup &group,
                                    const std::filesystem::path &part_path,
                                    const SourceFetchOptions &options,
                                    const SourceFetchHooks &hooks, std::string_view tag)
{
    const FetchContext context{.filename = filename,
                               .group = group,
                               .part_path = part_path,
                               .options = options,
                               .hooks = hooks,
                               .tag = tag};
    SourceFetchResult result;
    const std::string url = group_url(group);
    if (url.empty())
    {
        result.failures = "no download URL";
        return result;
    }
    const std::vector<std::string> urls = resolve_artifact_urls(url, options.mirrors);
    const bool network = std::ranges::any_of(
        urls, [](const std::string &candidate)
        { return candidate.starts_with("http://") || candidate.starts_with("https://"); });
    const int rounds = network && options.retries > 0 ? 3 : 1;
    for (int round = 1;; ++round)
    {
        result.failures.clear();
        if (try_candidates(context, urls, result))
        {
            result.ok = true;
            return result;
        }
        if (round >= rounds || context.stopping())
            break;
        const long wait = std::max(0L, options.round_wait) * (round == 1 ? 1 : 3);
        context.say("No URL gave a usable " + filename + "; trying them all again in " +
                    std::to_string(wait) + "s (round " + std::to_string(round + 1) + "/" +
                    std::to_string(rounds) + ")");
        if (!wait_for_round(context, wait))
            break;
    }
    std::error_code ignored;
    std::filesystem::remove(part_path, ignored);
    return result;
}
} // namespace alfs::runner
