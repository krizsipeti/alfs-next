#include "alfs/runner/SourcePrefetcher.hpp"

#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/SourceFetch.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace alfs::runner
{
namespace
{
/// @brief Lowest permitted worker count for a parallel prefetch run.
constexpr std::size_t kMinParallelJobs = 1;
/// @brief Highest permitted worker count for a parallel prefetch run.
constexpr std::size_t kMaxParallelJobs = 16;

/// @brief Result of staging one source artifact into the sources directory.
enum class ArtifactOutcome
{
    AlreadyValid,
    CopiedFromCache,
    Downloaded,
    Failed
};

/// @brief Writes one prefetch message, optionally under a shared console mutex.
/// @param options Prefetch options carrying the quiet flag.
/// @param console_mutex Optional mutex serializing worker output.
/// @param message Line to print.
/// @param to_stderr When true, the message goes to stderr, also when quiet.
/// @throws None.
void log_message(const PrefetchOptions &options, std::mutex *console_mutex,
                 const std::string &message, bool to_stderr = false)
{
    if (options.quiet && !to_stderr)
        return;
    std::ostream &stream = to_stderr ? std::cerr : std::cout;
    std::unique_lock<std::mutex> lock;
    if (console_mutex != nullptr)
        lock = std::unique_lock(*console_mutex);
    stream << message << '\n' << std::flush;
}

/// @brief Explains why a local file is unusable, turning read errors into a reason.
/// @param group Artifacts sharing the file name.
/// @param path File to check.
/// @return Empty when usable.
/// @throws None.
std::string file_problem(const ArtifactGroup &group, const std::filesystem::path &path)
{
    try
    {
        return source_file_problem(group, path);
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
}

/// @brief One file of a prefetch run and the settings it is staged with.
struct StageJob
{
    const PrefetchOptions &options;
    const std::string &filename;
    const ArtifactGroup &group;
    std::mutex *console_mutex;

    void say(const std::string &message, bool to_stderr = false) const
    {
        log_message(options, console_mutex, message, to_stderr);
    }
};

/// @brief Keeps a valid file in the sources directory, or removes a corrupt one.
/// @param job File to stage.
/// @param destination Its path in the sources directory.
/// @param[out] failed Set when a corrupt file cannot be removed.
/// @return True when the existing file is valid.
/// @throws None.
bool keep_existing(const StageJob &job, const std::filesystem::path &destination, bool &failed)
{
    std::error_code status_error;
    const std::filesystem::file_status status =
        std::filesystem::symlink_status(destination, status_error);
    if (status_error || !std::filesystem::exists(status))
        return false;
    if (std::filesystem::is_regular_file(status) && file_problem(job.group, destination).empty())
    {
        job.say("[PREFETCH] Valid " + job.filename + " already present");
        return true;
    }
    std::error_code remove_error;
    std::filesystem::remove(destination, remove_error);
    if (remove_error)
    {
        job.say("[PREFETCH] Unable to remove corrupt source " + destination.string() + ": " +
                    remove_error.message(),
                true);
        failed = true;
        return false;
    }
    job.say("[PREFETCH] Removed corrupt " + job.filename + " from sources");
    return false;
}

/// @brief Restores a valid copy from the source cache.
/// @param job File to stage.
/// @param destination Its path in the sources directory.
/// @return True when the cached copy was placed.
/// @throws None.
bool restore_from_cache(const StageJob &job, const std::filesystem::path &destination)
{
    if (job.options.source_cache_dir.empty())
        return false;
    const std::filesystem::path cached = job.options.source_cache_dir / job.filename;
    std::error_code cache_error;
    if (!std::filesystem::is_regular_file(cached, cache_error) || cache_error)
        return false;
    if (!file_problem(job.group, cached).empty())
    {
        job.say("[PREFETCH] Ignoring checksum-invalid cached " + job.filename);
        return false;
    }
    try
    {
        copy_file_atomically(cached, destination);
    }
    catch (const std::exception &error)
    {
        job.say("[PREFETCH] Unable to copy cached source " + cached.string() + ": " + error.what(),
                true);
        return false;
    }
    job.say("[PREFETCH] Restored " + job.filename + " from source cache");
    return true;
}

/// @brief Downloads the file with fetch_source_file() and renames it into place.
///
/// @details A file no checksum verified is reported with
/// unverified_source_warning() on stderr and as a `warning` message event.
///
/// @param job File to stage.
/// @param destination Its path in the sources directory.
/// @return True when a verified download was placed.
/// @throws std::runtime_error If the temporary file cannot be written.
bool download(const StageJob &job, const std::filesystem::path &destination)
{
    SourceFetchOptions fetch;
    fetch.mirrors = job.options.mirrors;
    fetch.retries = job.options.download_retries;
    fetch.connect_timeout = job.options.download_timeout;
    fetch.round_wait = job.options.download_round_wait;
    fetch.should_stop = []
    {
        return build_stop_requested();
    };
    SourceFetchHooks hooks;
    hooks.attempt_started = [&job](const std::string &url)
    {
        job.say("[PREFETCH] Downloading " + job.filename + " from " + url);
    };
    hooks.log = [&job](const std::string &line)
    {
        job.say(line);
    };

    const std::filesystem::path part_path = unique_sibling_path(destination, "part");
    const SourceFetchResult result =
        fetch_source_file(job.filename, job.group, part_path, fetch, hooks, "[PREFETCH]");
    if (!result.ok)
    {
        job.say("[PREFETCH] Unable to obtain source artifact " + job.filename + " (" +
                    result.failures + ")",
                true);
        return false;
    }
    std::error_code rename_error;
    std::filesystem::rename(part_path, destination, rename_error);
    if (rename_error)
    {
        std::error_code ignored;
        std::filesystem::remove(part_path, ignored);
        job.say("[PREFETCH] Unable to place downloaded source " + job.filename + ": " +
                    rename_error.message(),
                true);
        return false;
    }
    job.say("[PREFETCH] Downloaded " + job.filename);
    const std::string warning =
        unverified_source_warning(job.filename, job.group, result.served_url);
    if (!warning.empty())
    {
        job.say("[WARN] " + warning, true);
        EventStream::process().message("warning", warning);
    }
    return true;
}

/// @brief Stages one file through the sources check, the cache, and a download.
/// @param job File to stage.
/// @return Outcome category used to update the run summary.
/// @throws None.
ArtifactOutcome stage_artifact(const StageJob &job)
{
    if (!is_safe_source_filename(job.filename))
    {
        job.say("[PREFETCH] Unsafe source artifact filename: " + job.filename, true);
        return ArtifactOutcome::Failed;
    }
    const std::filesystem::path destination = job.options.sources_dir / job.filename;
    bool failed = false;
    if (keep_existing(job, destination, failed))
        return ArtifactOutcome::AlreadyValid;
    if (failed)
        return ArtifactOutcome::Failed;
    if (restore_from_cache(job, destination))
        return ArtifactOutcome::CopiedFromCache;
    if (job.options.verify_only)
    {
        job.say("[PREFETCH] Missing source artifact under --verify-only: " + job.filename, true);
        return ArtifactOutcome::Failed;
    }
    try
    {
        return download(job, destination) ? ArtifactOutcome::Downloaded : ArtifactOutcome::Failed;
    }
    catch (const std::exception &error)
    {
        job.say("[PREFETCH] Unable to obtain source artifact " + job.filename + ": " + error.what(),
                true);
        return ArtifactOutcome::Failed;
    }
}

/// @brief Adds one outcome to the summary.
/// @param summary Counters to update.
/// @param outcome Outcome of a file.
/// @param filename The file, recorded when it failed.
/// @throws None.
void count_outcome(PrefetchSummary &summary, ArtifactOutcome outcome, const std::string &filename)
{
    switch (outcome)
    {
    case ArtifactOutcome::AlreadyValid:
        ++summary.already_valid;
        break;
    case ArtifactOutcome::CopiedFromCache:
        ++summary.copied_from_cache;
        break;
    case ArtifactOutcome::Downloaded:
        ++summary.downloaded;
        break;
    case ArtifactOutcome::Failed:
        ++summary.failed;
        summary.failed_artifacts.push_back(filename);
        break;
    }
}
} // namespace

bool artifact_checksum_matches(const core::SourceArtifact &artifact,
                               const std::filesystem::path &path)
{
    return file_problem({&artifact}, path).empty();
}

SourcePrefetcher::SourcePrefetcher(PrefetchOptions options)
    : options_(std::move(options))
{
    options_.parallel_jobs = std::clamp(options_.parallel_jobs, kMinParallelJobs, kMaxParallelJobs);
}

PrefetchSummary SourcePrefetcher::prefetch_plan(const core::BuildPlan &plan) const
{
    std::error_code directory_error;
    std::filesystem::create_directories(options_.sources_dir, directory_error);
    if (directory_error)
        throw std::runtime_error("Unable to create sources directory " +
                                 options_.sources_dir.string() + ": " + directory_error.message());

    // Every artifact of a name counts, so a checksum or URL of a later node is kept.
    ArtifactGroups groups;
    std::vector<std::string> order;
    for (const std::string &node_id : plan.execution_order)
    {
        const auto node = plan.nodes.find(node_id);
        if (node == plan.nodes.end())
            continue;
        for (const core::SourceArtifact &artifact : node->second.artifacts)
        {
            auto &group = groups[artifact.filename];
            if (group.empty())
                order.push_back(artifact.filename);
            group.push_back(&artifact);
        }
    }

    PrefetchSummary summary;
    summary.total_unique = order.size();
    std::atomic_size_t next_index{0};
    std::size_t finished = 0; // guarded by summary_mutex
    std::mutex console_mutex;
    std::mutex summary_mutex;
    const auto worker = [&]
    {
        for (std::size_t index = next_index.fetch_add(1); index < order.size();
             index = next_index.fetch_add(1))
        {
            const std::string &filename = order[index];
            const ArtifactOutcome outcome = stage_artifact({.options = options_,
                                                            .filename = filename,
                                                            .group = groups.at(filename),
                                                            .console_mutex = &console_mutex});
            const std::scoped_lock lock(summary_mutex);
            ++finished;
            if (options_.on_artifact)
                options_.on_artifact(finished, order.size(), filename,
                                     outcome != ArtifactOutcome::Failed);
            count_outcome(summary, outcome, filename);
        }
    };
    {
        // jthreads join on every exit, also when starting a later one throws.
        std::vector<std::jthread> workers;
        const std::size_t worker_count = std::min(options_.parallel_jobs, order.size());
        workers.reserve(worker_count);
        for (std::size_t index = 0; index < worker_count; ++index)
            workers.emplace_back(worker);
    }
    return summary;
}

bool SourcePrefetcher::fetch_single_artifact(const core::SourceArtifact &artifact) const
{
    const ArtifactGroup group{&artifact};
    return stage_artifact({.options = options_,
                           .filename = artifact.filename,
                           .group = group,
                           .console_mutex = nullptr}) != ArtifactOutcome::Failed;
}
} // namespace alfs::runner
