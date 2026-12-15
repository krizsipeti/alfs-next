#pragma once
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Stores paths, mirror prefixes, and concurrency options for a prefetch run.
struct PrefetchOptions
{
    /// @brief Target directory that receives every verified source artifact.
    std::filesystem::path sources_dir = "/mnt/lfs/sources";
    /// @brief Optional local directory checked before any network transfer.
    std::filesystem::path source_cache_dir;
    /// @brief Original URL prefixes mapped to replacement mirror prefixes.
    std::map<std::string, std::string> mirrors;
    /// @brief Extra download attempts after a transient failure.
    int download_retries = 4;
    /// @brief Seconds a download may spend connecting to a server.
    long download_timeout = 30;
    /// @brief Number of concurrent workers, clamped to the range [1, 16].
    std::size_t parallel_jobs = 4;
    /// @brief Verifies local files and cache entries without network transfers.
    bool verify_only = false;
    /// @brief Suppresses per-artifact progress lines when true.
    bool quiet = false;
    /// @brief Called after each artifact with the artifacts done, the total, the filename, and
    ///        whether it succeeded; serialized, may be empty.
    std::function<void(std::size_t, std::size_t, const std::string &, bool)> on_artifact;
};

/// @brief Counts the outcome of a prefetch run for reporting and exit status.
struct PrefetchSummary
{
    /// @brief Number of distinct artifact filenames discovered in the plan.
    std::size_t total_unique = 0;
    /// @brief Artifacts already present and checksum-valid in sources_dir.
    std::size_t already_valid = 0;
    /// @brief Artifacts restored from the local source cache directory.
    std::size_t copied_from_cache = 0;
    /// @brief Artifacts downloaded over HTTP(S) and checksum-verified.
    std::size_t downloaded = 0;
    /// @brief Artifacts that could not be provided or verified.
    std::size_t failed = 0;
    /// @brief Filenames of every artifact that failed, in discovery order.
    std::vector<std::string> failed_artifacts;
};

/// @brief Verifies a local file against an artifact's recorded checksum.
///
/// Artifacts without a checksum are accepted so unsigned patches and secondary
/// archives referenced by the books still pass verification. An empty file never
/// matches, with or without a checksum: it is what an empty HTTP body or an
/// interrupted copy leaves behind. Unsupported digest names and unreadable files
/// are reported as a mismatch rather than an exception.
///
/// @param artifact Artifact describing the expected hash algorithm and digest.
/// @param path Local file to verify.
/// @return True when the file is not empty and the checksum is absent or matches.
/// @throws None.
[[nodiscard]] bool artifact_checksum_matches(const core::SourceArtifact &artifact,
                                             const std::filesystem::path &path);

/// @brief Expands an original artifact URL into mirror-first download candidates.
///
/// The longest matching key prefix in @p mirrors is replaced by its configured
/// value. When the replacement produces a different URL, the mirrored URL is
/// returned first and the untouched upstream URL second so a failed mirror can
/// fall back to the canonical download location.
///
/// A URL of a redirector that sends each request to a random mirror
/// (`ftpmirror.gnu.org`) also gets the redirector's master server
/// (`ftp.gnu.org/gnu`) as the last candidate, for when every mirror it picks
/// is broken.
///
/// @param original_url Canonical source URL recorded in the build plan.
/// @param mirrors Original URL prefixes mapped to replacement mirror prefixes.
/// @return One to three candidate URLs ordered by download priority.
/// @throws None.
[[nodiscard]] std::vector<std::string>
resolve_artifact_urls(std::string_view original_url,
                      const std::map<std::string, std::string> &mirrors);

/// @brief Prefetches every source artifact of a build plan in parallel.
///
/// Artifacts already present in the sources directory are checksum-verified,
/// corrupt copies are removed, and missing files are restored from the local
/// source cache or downloaded through mirror-then-upstream URL fallback. All
/// filesystem mutations happen through `.part` files and atomic renames so an
/// interrupted run never leaves a truncated artifact in place.
class SourcePrefetcher
{
public:
    /// @brief Creates a prefetcher after clamping the worker count to [1, 16].
    ///
    /// @param options Source, cache, mirror, and concurrency settings for the run.
    /// @throws None.
    explicit SourcePrefetcher(PrefetchOptions options);

    /// @brief Prefetches and verifies every unique artifact referenced by a plan.
    ///
    /// Collects plan artifacts in execution order, deduplicates them by filename,
    /// and processes them across the configured worker count. Filenames containing
    /// path separators or `..` segments are rejected and counted as failures before
    /// any path is built from them. Console output and summary counters are
    /// serialized through internal synchronization.
    ///
    /// @param plan Build plan whose artifacts should be staged.
    /// @return Counters describing valid, cached, downloaded, and failed artifacts.
    /// @throws std::runtime_error If the sources directory cannot be created.
    [[nodiscard]] PrefetchSummary prefetch_plan(const core::BuildPlan &plan) const;

    /// @brief Ensures one artifact is present, verified, and atomically placed.
    ///
    /// Checks the target file first, then the optional local cache, and finally
    /// downloads through mirror-then-upstream URL candidates over HTTP(S). Every
    /// failure path removes the `.part` file it created.
    ///
    /// @param artifact Source artifact to stage in the sources directory.
    /// @return True when a checksum-valid copy exists in the sources directory.
    /// @throws None.
    [[nodiscard]] bool fetch_single_artifact(const core::SourceArtifact &artifact) const;

private:
    PrefetchOptions options_;
};

} // namespace alfs::runner
