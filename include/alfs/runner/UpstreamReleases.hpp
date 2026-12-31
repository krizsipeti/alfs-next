#pragma once

#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/runner/FirmwareRefs.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/KernelRelease.hpp"
#include "alfs/runner/SourceFetch.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{

/// @brief One downloadable file of an upstream release.
struct UpstreamFile
{
    /// @brief File name, also the name in the sources directory.
    std::string name;
    /// @brief Download URL.
    std::string url;
    /// @brief Checksum the upstream publishes, as `<algorithm>:<hex>` (`sha256` or `md5`);
    ///        empty when there is none.
    std::string checksum;

    /// @brief Compares every field.
    /// @param other File to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const UpstreamFile &other) const = default;
};

/// @brief One release an upstream offers.
struct UpstreamCandidate
{
    /// @brief Version read from the tag or file name.
    std::string version;
    /// @brief Git tag; empty for files found on a web page.
    std::string tag;
    /// @brief Commit of the tag or branch, when the source tells it.
    std::string commit;
    /// @brief The upstream marks the release as a pre-release (GitHub).
    bool prerelease = false;
    /// @brief Release files: GitHub release assets, or the files of a page or project.
    std::vector<UpstreamFile> files;
    /// @brief Source archive of the tag or commit (Git hosts); empty when there is none.
    std::string archive_url;
};

/// @brief The release `custom-update` picked and the file it downloads.
struct UpstreamChoice
{
    /// @brief The release.
    UpstreamCandidate candidate;
    /// @brief The file of the release that becomes the package's source.
    UpstreamFile file;
};

/// @brief Lists the branches and tags of a Git repository; injectable for tests.
using GitRefLister = std::function<std::vector<FirmwareRef>(const std::string &url)>;

/// @brief Base URLs of the web services releases are read from; tests point them elsewhere.
struct UpstreamEndpoints
{
    /// @brief GitHub's REST API.
    std::string github_api = std::string(kDefaultGithubApiBase);
    /// @brief GitHub's web site, which serves the tag archives.
    std::string github_web = "https://github.com";
    /// @brief SourceForge's web site, which serves the project feeds.
    std::string sourceforge = "https://sourceforge.net";
    /// @brief SourceForge's download redirector.
    std::string sourceforge_downloads = "https://downloads.sourceforge.net";
};

/// @brief How the release lists are read.
struct UpstreamAccess
{
    /// @brief Downloads a page, feed, or API answer; http_text_fetcher() when empty.
    TextFetcher fetch_text;
    /// @brief Lists Git refs; list_git_refs() when empty.
    GitRefLister list_refs;
    /// @brief Base URLs of GitHub and SourceForge.
    UpstreamEndpoints endpoints;
};

/// @brief Lists the branches and tags of a Git repository with `git ls-remote`.
/// @details Git runs without a terminal or prompts, only over its file, git, http, and https
/// transports (never `ext::`), with the URL after `--`, and is stopped after a minute.
/// @param url Repository URL or absolute path of a local repository.
/// @return Branches and tags (tags peeled to their commits).
/// @throws std::runtime_error If Git cannot run or cannot read the repository.
[[nodiscard]] std::vector<FirmwareRef> list_git_refs(const std::string &url);

/// @brief Turns the tags (or the followed branch) of a repository into release candidates.
/// @param refs Refs from list_git_refs().
/// @param recipe Recipe with a `git` source.
/// @return One candidate per tag with a version (versions from `tag_pattern` or
///         core::version_from_tag()), each with its archive URL; for a branch, its head as
///         the version `git.<12 digits of the commit>`.
/// @throws std::runtime_error If the followed branch does not exist.
[[nodiscard]] std::vector<UpstreamCandidate>
git_tag_candidates(const std::vector<FirmwareRef> &refs, const core::CustomRecipe &recipe);

/// @brief Reads the releases of a GitHub REST API answer.
/// @param releases_json Answer of `GET /repos/<owner>/<name>/releases`.
/// @param recipe Recipe with a `github` source.
/// @param endpoints Base URLs; the tag archives are on `github_web`.
/// @return One candidate per published release whose tag gives a version, with its assets
///         (and their SHA-256 digests when GitHub lists them); drafts are skipped.
/// @throws std::runtime_error If the answer is not a list of releases (an API error).
[[nodiscard]] std::vector<UpstreamCandidate>
github_release_candidates(std::string_view releases_json, const core::CustomRecipe &recipe,
                          const UpstreamEndpoints &endpoints);

/// @brief Collects the link targets of an HTML page.
/// @param html Page text.
/// @return Values of the `href` attributes in page order, with `&amp;` decoded.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::string> html_links(std::string_view html);

/// @brief Resolves a link of a page against the page's URL.
/// @param page_url URL of the page.
/// @param link Link target: absolute, host-relative (`/path`), or relative.
/// @return The absolute URL without fragment, or empty for links that lead nowhere useful
///         (`mailto:`, `javascript:`, fragments, other schemes).
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string resolve_link(std::string_view page_url, std::string_view link);

/// @brief Turns the links of a download page into release candidates.
/// @param html Page text.
/// @param page_url URL of the page.
/// @param recipe Recipe with an `html` source.
/// @return One candidate per version, with every file of that version.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<UpstreamCandidate> html_file_candidates(std::string_view html,
                                                                  std::string_view page_url,
                                                                  const core::CustomRecipe &recipe);

/// @brief Turns a SourceForge project feed into release candidates.
/// @param rss Text of `https://sourceforge.net/projects/<project>/rss?path=/<path>`.
/// @param recipe Recipe with a `sourceforge` source.
/// @param endpoints Base URLs; files download through `sourceforge_downloads`.
/// @return One candidate per version, with every file of that version and its MD5.
/// @throws std::runtime_error If the feed is not valid XML.
[[nodiscard]] std::vector<UpstreamCandidate>
sourceforge_file_candidates(std::string_view rss, const core::CustomRecipe &recipe,
                            const UpstreamEndpoints &endpoints);

/// @brief Reads the release candidates of a tracked recipe from its upstream.
/// @param recipe Recipe with a source table.
/// @param access Network access and base URLs.
/// @return Candidates in the order the upstream lists them.
/// @throws std::runtime_error If the upstream cannot be read.
[[nodiscard]] std::vector<UpstreamCandidate>
list_upstream_candidates(const core::CustomRecipe &recipe, const UpstreamAccess &access);

/// @brief Picks the release of a tracked recipe and the file to download.
///
/// @details Candidates are kept when their version is valid, they are not pre-releases
/// (unless the source accepts them), they are in the source's `series`, they equal the
/// pinned `version` when the recipe has one, and they have a file: a release file
/// matching `file_pattern`, else a source archive named after the version, preferring
/// `.tar.xz` (core::source_archive_rank()), else the tag or commit archive. The newest
/// version (core::compare_versions()) wins.
///
/// @param recipe Recipe with a source table.
/// @param candidates Candidates from list_upstream_candidates().
/// @return The release and its file; an archive of a Git host is named `<id>-<version>`
///         with the archive's suffix.
/// @throws std::runtime_error If no candidate fits.
[[nodiscard]] UpstreamChoice
select_upstream_release(const core::CustomRecipe &recipe,
                        const std::vector<UpstreamCandidate> &candidates);

/// @brief Looks at a downloaded release file before it is removed.
///
/// @details Called with the verified file in its private temporary directory; what it
/// throws ends the download as a failure.
using ReleaseInspector = std::function<void(const std::filesystem::path &file)>;

/// @brief Downloads the file of a picked release and records it for the lock.
///
/// @details The file is fetched with fetch_source_file() (mirrors, retries, and the
/// content check) into a private temporary directory and checked against the upstream's
/// checksum when it publishes one; its SHA-256 and size are recorded. When
/// @p source_cache_dir is set, the file is also copied there, so `build` and `prefetch`
/// find it. The temporary directory is removed before the function returns.
///
/// @param recipe Recipe with a source table.
/// @param choice Picked release and file.
/// @param options Download settings.
/// @param hooks Progress and message callbacks.
/// @param source_cache_dir Prefetched sources directory, or empty.
/// @param inspect Called with the verified file before it is copied and removed; empty for
///        none.
/// @return The release to record in the lock, stamped with the current UTC time.
/// @throws std::runtime_error If the file name is unsafe, the download fails, or
///         @p inspect throws it.
[[nodiscard]] core::CustomRelease
download_custom_release(const core::CustomRecipe &recipe, const UpstreamChoice &choice,
                        const SourceFetchOptions &options, const SourceFetchHooks &hooks,
                        const std::filesystem::path &source_cache_dir,
                        const ReleaseInspector &inspect = {});

} // namespace alfs::runner
