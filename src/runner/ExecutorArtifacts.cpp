#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/SourceFetch.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <sys/stat.h>

#include "DownloadProgress.hpp"
#include "ExecutorDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Maximum workers used to download one package's missing artifacts.
constexpr std::size_t kMaxPackageDownloadWorkers = 4;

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
/// @brief Names a download in progress lines: the file, and the package when it differs.
/// @param node Package the file belongs to.
/// @param filename File name.
/// @return `file (package)` or `file`.
/// @throws None.
std::string format_artifact_label(const core::PackageNode &node, const std::string &filename)
{
    if (!node.name.empty() && node.name != filename)
        return filename + " (" + node.name + ")";
    return filename;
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
    std::ranges::transform(value, value.begin(),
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
        if (artifact.is_patch || !is_archive_filename(artifact.filename))
            continue;
        if (fallback == nullptr)
            fallback = &artifact;

        const std::string stem = normalize_primary_name(archive_stem(artifact.filename));
        if (!xml_name.empty() && stem == xml_name)
            return &artifact;
    }
    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (artifact.is_patch || !is_archive_filename(artifact.filename))
            continue;
        const std::string stem = normalize_primary_name(archive_stem(artifact.filename));
        for (const std::string &candidate : {xml_name, node_name, package_name})
        {
            if (!candidate.empty() && (stem.starts_with(candidate) || candidate.starts_with(stem)))
                return &artifact;
        }
    }
    return fallback;
}

namespace
{
/// @brief Shared state of one package's parallel source downloads.
struct DownloadBatch
{
    /// @brief Starts a batch with no finished downloads.
    /// @param batch_node Package whose sources are downloaded.
    /// @param batch_options Build options with mirrors, cache, and retries.
    /// @param batch_groups Artifacts keyed by file name.
    /// @param batch_total Number of downloads in the batch.
    /// @throws None.
    DownloadBatch(const core::PackageNode &batch_node, const BuildOptions &batch_options,
                  const ArtifactGroups &batch_groups, std::size_t batch_total);

    const core::PackageNode &node;
    const BuildOptions &options;
    const ArtifactGroups &groups;
    SourceFetchOptions fetch;
    std::size_t total = 0;
    std::mutex output_mutex;
    std::atomic_size_t completed{0};
};

/// @brief Gives the download settings of a build.
/// @param options Build options with mirrors, retries, and timeouts.
/// @return Settings whose downloads end on build_stop_requested().
/// @throws None.
SourceFetchOptions fetch_options_of(const BuildOptions &options)
{
    SourceFetchOptions fetch;
    fetch.mirrors = options.mirrors;
    fetch.retries = options.download_retries;
    fetch.connect_timeout = options.download_timeout;
    fetch.round_wait = options.download_round_wait;
    fetch.allow_file_urls = options.allow_file_urls;
    fetch.should_stop = []
    {
        return build_stop_requested();
    };
    return fetch;
}

DownloadBatch::DownloadBatch(const core::PackageNode &batch_node, const BuildOptions &batch_options,
                             const ArtifactGroups &batch_groups, std::size_t batch_total)
    : node(batch_node)
    , options(batch_options)
    , groups(batch_groups)
    , fetch(fetch_options_of(batch_options))
    , total(batch_total)
{
}

/// @brief Groups a package's artifacts by file name and rejects unsafe names.
/// @param node Package whose artifacts are grouped.
/// @return Artifacts with a file name, keyed by that name.
/// @throws std::runtime_error If a file name is unsafe (is_safe_source_filename()): not a
///         single path component, or only an archive suffix.
ArtifactGroups collect_artifact_groups(const core::PackageNode &node)
{
    ArtifactGroups groups;
    add_artifact_groups(node.artifacts, groups);
    for (const auto &[filename, group] : groups)
    {
        if (!is_safe_source_filename(filename))
            throw std::runtime_error("Unsafe source artifact filename: " + filename);
    }
    return groups;
}

/// @brief Deletes an unusable source or cache file.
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
/// @param group Artifacts sharing the file name.
/// @param options Build options naming the sources directory.
/// @return True when the existing file is usable.
/// @throws std::runtime_error If the entry is not a regular file, cannot be removed, or is
/// unusable without a download URL.
bool keep_existing_source(const std::string &filename, const ArtifactGroup &group,
                          const BuildOptions &options)
{
    const std::filesystem::path destination = options.sources_dir / filename;
    if (!std::filesystem::exists(destination))
        return false;
    if (!std::filesystem::is_regular_file(destination))
        throw std::runtime_error("Source artifact is not a regular file: " + destination.string());
    const std::string problem = source_file_problem(group, destination);
    if (problem.empty())
        return true;
    if (group_url(group).empty())
        throw std::runtime_error("Unusable source " + filename + " (" + problem +
                                 ") and no download URL to fetch it again");
    remove_unusable_file(destination, "source");
    std::cout << "[SOURCE] Removed unusable " << filename << " (" << problem
              << "); fetching it again\n"
              << std::flush;
    return false;
}

/// @brief Copies a usable `source_cache_dir` entry into the sources directory.
/// @param filename Artifact file name.
/// @param group Artifacts sharing the file name.
/// @param options Build options naming both directories.
/// @return True when the prefetched copy was used.
/// @throws std::runtime_error If copying fails.
bool use_prefetched_source(const std::string &filename, const ArtifactGroup &group,
                           const BuildOptions &options)
{
    if (options.source_cache_dir.empty())
        return false;
    const std::filesystem::path prefetched_path = options.source_cache_dir / filename;
    std::error_code prefetched_error;
    if (!std::filesystem::is_regular_file(prefetched_path, prefetched_error) || prefetched_error)
        return false;
    const std::string problem = source_file_problem(group, prefetched_path);
    if (!problem.empty())
    {
        std::cout << "[CACHE] Ignoring unusable prefetched " << filename << " (" << problem << ")\n"
                  << std::flush;
        return false;
    }
    copy_file_atomically(prefetched_path, options.sources_dir / filename);
    std::cout << "[CACHE] Using prefetched " << filename << '\n' << std::flush;
    return true;
}

/// @brief Copies a usable download-cache entry in, or deletes an unusable one.
/// @param filename Artifact file name.
/// @param group Artifacts sharing the file name.
/// @param options Build options naming the cache and sources directories.
/// @return True when the cached copy was used.
/// @throws std::runtime_error If the cache entry cannot be inspected, removed, or copied.
bool use_cached_source(const std::string &filename, const ArtifactGroup &group,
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
        problem = source_file_problem(group, cache_path);
    if (!problem.empty())
    {
        remove_unusable_file(cache_path, "cached source");
        std::cout << "[CACHE] Invalid cached " << filename << " (" << problem
                  << "); downloading fresh\n"
                  << std::flush;
        return false;
    }
    copy_file_atomically(cache_path, options.sources_dir / filename);
    std::cout << "[CACHE] Using cached " << filename << "\n" << std::flush;
    return true;
}

/// @brief Copies a usable download into the cache and moves it into the sources directory.
/// @param batch Shared download state of the package.
/// @param filename Artifact file name.
/// @param part_path Checked temporary download.
/// @throws std::runtime_error If the file cannot be renamed into place.
void place_download(const DownloadBatch &batch, const std::string &filename,
                    const std::filesystem::path &part_path)
{
    if (!batch.options.cache_dir.empty())
        copy_file_atomically(part_path, batch.options.cache_dir / filename);
    std::error_code rename_error;
    std::filesystem::rename(part_path, batch.options.sources_dir / filename, rename_error);
    if (rename_error)
        throw std::runtime_error("Unable to place downloaded source " + filename + ": " +
                                 rename_error.message());
}

/// @brief Downloads one artifact through fetch_source_file() and places it.
///
/// @details A file no checksum verified is reported with
/// unverified_source_warning() on stderr and as a `warning` message event.
///
/// @param batch Shared download state of the package.
/// @param filename Artifact file name.
/// @throws std::runtime_error Naming every candidate's failure in the last round when none was
///         usable.
void fetch_missing_artifact(DownloadBatch &batch, const std::string &filename)
{
    const ArtifactGroup &group = batch.groups.at(filename);
    if (group_url(group).empty())
        throw std::runtime_error("Missing source file with no download URL: " + filename);
    const std::filesystem::path part_path = batch.options.sources_dir / (filename + ".part");
    detail::DownloadProgress progress(format_artifact_label(batch.node, filename), filename,
                                      batch.output_mutex, batch.completed, batch.total);
    const SourceFetchResult result =
        fetch_source_file(filename, group, part_path, batch.fetch, progress.hooks(), "[FETCH]");
    if (!result.ok)
        throw std::runtime_error("No usable download for " + filename + " (" + result.failures +
                                 ").");
    const std::string warning = unverified_source_warning(filename, group, result.served_url);
    if (!warning.empty())
    {
        {
            const std::scoped_lock lock(batch.output_mutex);
            std::cerr << "[WARN] " << warning << '\n' << std::flush;
        }
        EventStream::process().message("warning", warning);
    }
    place_download(batch, filename, part_path);
}

/// @brief Downloads the missing artifacts with up to four parallel workers.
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
    {
        // jthreads join on every exit, also when starting a later one throws.
        std::vector<std::jthread> workers;
        const std::size_t worker_count = std::min(kMaxPackageDownloadWorkers, missing.size());
        workers.reserve(worker_count);
        for (std::size_t worker_index = 0; worker_index < worker_count; ++worker_index)
            workers.emplace_back(worker);
    }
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
/// concurrently through fetch_source_file(), mirrors first.
///
/// @param node Package whose source artifacts must be prepared before sandbox execution.
/// @param options Normalized source, cache, and mirror settings for this build.
/// @return None.
/// @throws std::runtime_error If filenames are unsafe, no candidate URL gives a
/// usable file, source preparation fails, or `options.offline` finds an
/// artifact that is missing locally and would need a fetch.
void prepare_node_artifacts(const core::PackageNode &node, const BuildOptions &options)
{
    const ArtifactGroups groups = collect_artifact_groups(node);
    std::vector<std::string> missing_artifacts;
    for (const auto &[filename, group] : groups)
    {
        if (keep_existing_source(filename, group, options) ||
            use_prefetched_source(filename, group, options) ||
            use_cached_source(filename, group, options))
            continue;
        if (group_url(group).empty())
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
    if (options.offline)
    {
        // Everything usable locally was kept above; the rest would be a
        // network fetch, which --offline refuses instead of attempting.
        std::string files;
        for (const std::string &filename : missing_artifacts)
        {
            if (!files.empty())
            {
                files += ", ";
            }
            files += filename;
        }
        throw std::runtime_error(
            "--offline refuses this build: source file(s) are missing locally and fetching "
            "them needs the network: " +
            files + ". Prefetch them into the sources or cache directory, or drop --offline.");
    }
    DownloadBatch batch(node, options, groups, missing_artifacts.size());
    run_download_batch(batch, missing_artifacts);
}

std::string sources_directory_problem(const BuildOptions &options)
{
    if (!core::is_same_or_below(options.sources_dir, options.rootfs_dir))
        return {};
    std::filesystem::path current = core::normal_path(options.rootfs_dir);
    for (const std::filesystem::path &part :
         core::normal_path(options.sources_dir).lexically_relative(current))
    {
        if (part == ".")
            continue;
        current /= part;
        struct stat status{};
        if (::lstat(current.c_str(), &status) != 0)
        {
            if (errno == ENOENT)
                return {};
            return "Unable to inspect " + current.string() + ": " + core::errno_text(errno);
        }
        if (S_ISLNK(status.st_mode))
            return current.string() +
                   " is a symbolic link, which a build step may have put in place of the "
                   "directory; alfs-next does not follow it out of the root filesystem. Make it "
                   "a directory again, or keep the sources outside the rootfs with --sources.";
        if (!S_ISDIR(status.st_mode))
            return current.string() + " is not a directory.";
    }
    return {};
}
} // namespace detail

} // namespace alfs::runner
