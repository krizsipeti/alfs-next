#pragma once

#include "alfs/runner/SourceFiles.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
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

/// @brief Download settings shared by `build`, `add`, and `prefetch`.
struct SourceFetchOptions
{
    /// @brief Original URL prefixes mapped to mirror prefixes.
    std::map<std::string, std::string> mirrors;
    /// @brief Extra attempts per URL, and extra requests to a redirector that
    ///        served a bad file; 0 also means a single round.
    int retries = 4;
    /// @brief Connect timeout in seconds.
    long connect_timeout = 30;
    /// @brief Seconds before the second round over every URL (the third waits
    ///        three times as long); rounds happen only for an HTTP(S) URL.
    long round_wait = 30;
    /// @brief Accept `file://` sources (test fixtures only).
    bool allow_file_urls = false;
    /// @brief Polled during transfers and waits; true stops the download.
    std::function<bool()> should_stop;
};

/// @brief What a caller shows while a file is fetched; every hook is optional.
struct SourceFetchHooks
{
    /// @brief A transfer from this URL starts.
    std::function<void(const std::string &url)> attempt_started;
    /// @brief Bytes expected (0 when unknown) and received so far.
    std::function<void(long long total, long long now)> progress;
    /// @brief The transfer ended: whether the file is usable, and its size.
    std::function<void(bool usable, std::uintmax_t size)> attempt_finished;
    /// @brief One message line without a trailing newline, such as a retry notice.
    std::function<void(const std::string &line)> log;
};

/// @brief Result of fetch_source_file().
struct SourceFetchResult
{
    /// @brief Whether a usable file is at the requested path.
    bool ok = false;
    /// @brief URL that served the usable file, after redirects.
    std::string served_url;
    /// @brief Every URL of the last round with its reason, when none was usable.
    std::string failures;
};

/// @brief Downloads a source file from its mirror and upstream URLs until one is usable.
///
/// @details The URL of the group (group_url()) is expanded with
/// resolve_artifact_urls(). Each candidate is downloaded with http_download()
/// (its retries, User-Agents, and content check) and then checked with
/// source_file_problem(); a redirected request that delivered a bad file is
/// asked again, up to `retries` times, since the redirector picks another
/// mirror. When no URL works and one is HTTP(S), all of them are tried again
/// after `round_wait` and three times that. Messages are passed to the log
/// hook prefixed with @p tag.
///
/// @param filename File name, used in messages and for the content check.
/// @param group Artifacts naming the file, with their checksums and URL.
/// @param part_path Temporary path; holds the usable file on success, removed otherwise.
/// @param options Mirrors, retries, timeouts, and the stop predicate.
/// @param hooks Progress and message callbacks.
/// @param tag Message prefix such as `[FETCH]`.
/// @return Whether it worked, where the file came from, and why each URL failed.
/// @throws std::runtime_error If the temporary file cannot be written or read.
[[nodiscard]] SourceFetchResult fetch_source_file(const std::string &filename,
                                                  const ArtifactGroup &group,
                                                  const std::filesystem::path &part_path,
                                                  const SourceFetchOptions &options,
                                                  const SourceFetchHooks &hooks,
                                                  std::string_view tag);
} // namespace alfs::runner
