#include "alfs/runner/UpstreamReleases.hpp"

#include "alfs/core/CustomSource.hpp"
#include "alfs/core/UpstreamVersion.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::runner
{

namespace
{
/// @brief Rank given to a release file without a known archive suffix.
constexpr int kUnknownSuffixRank = 1000;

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

/// @brief A private temporary directory, removed with everything in it.
class PrivateTempDirectory
{
public:
    /// @brief Creates the directory with `mkdtemp` below the system's temporary directory.
    /// @throws std::system_error If the directory cannot be created.
    PrivateTempDirectory()
    {
        std::string name_template =
            (std::filesystem::temp_directory_path() / "alfs-next-custom-XXXXXX").string();
        if (mkdtemp(name_template.data()) == nullptr)
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path_ = name_template;
    }

    /// @brief Removes the directory and its contents; errors are ignored.
    /// @throws None.
    ~PrivateTempDirectory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    PrivateTempDirectory(const PrivateTempDirectory &) = delete;
    PrivateTempDirectory &operator=(const PrivateTempDirectory &) = delete;
    PrivateTempDirectory(PrivateTempDirectory &&) = delete;
    PrivateTempDirectory &operator=(PrivateTempDirectory &&) = delete;

    /// @brief Returns the directory.
    /// @return Path of the directory.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// @brief Tells whether a release file is named after its version (`<name>-<version>.<suffix>`).
/// @param name File name.
/// @param version Version of the release.
/// @return True when the name without its archive suffix ends in `-`, `_`, or `v` and the
///         version.
/// @throws None.
bool named_after_version(std::string_view name, std::string_view version)
{
    const std::string_view suffix = core::source_archive_suffix(name);
    if (suffix.empty())
        return false;
    const std::string_view stem = name.substr(0, name.size() - suffix.size());
    if (!stem.ends_with(version) || stem.size() == version.size())
        return false;
    const char before = stem[stem.size() - version.size() - 1];
    return before == '-' || before == '_' || before == 'v';
}

/// @brief Picks the file of a release that becomes the package's source.
/// @param recipe Recipe with a source table.
/// @param candidate The release.
/// @return A release file (matching `file_pattern`, else a source archive named after the
///         version, the best archive suffix first), else the tag or commit archive, else no
///         value.
/// @throws std::regex_error If the file pattern is invalid (recipes are checked when read).
std::optional<UpstreamFile> release_file(const core::CustomRecipe &recipe,
                                         const UpstreamCandidate &candidate)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    const UpstreamFile *chosen = nullptr;
    int chosen_rank = 0;
    for (const UpstreamFile &file : candidate.files)
    {
        if (!source.file_pattern.empty())
        {
            if (!core::version_from_pattern(file.name, source.file_pattern))
                continue;
        }
        else if (source.type == core::CustomSourceType::GitHub &&
                 !named_after_version(file.name, candidate.version))
            continue;
        const std::string_view suffix = core::source_archive_suffix(file.name);
        if (suffix.empty() && source.file_pattern.empty())
            continue;
        const int rank = suffix.empty() ? kUnknownSuffixRank : core::source_archive_rank(suffix);
        if (chosen == nullptr || rank < chosen_rank)
        {
            chosen = &file;
            chosen_rank = rank;
        }
    }
    if (chosen != nullptr)
        return *chosen;
    if (candidate.archive_url.empty())
        return std::nullopt;
    const std::string url_name =
        candidate.archive_url.substr(candidate.archive_url.find_last_of('/') + 1);
    std::string_view suffix = core::source_archive_suffix(url_name);
    if (suffix.empty())
        suffix = ".tar.gz";
    return UpstreamFile{.name = recipe.id + "-" + candidate.version + std::string(suffix),
                        .url = candidate.archive_url,
                        .checksum = {}};
}

/// @brief Counts why candidates were left out, for the message when none fits.
struct SkipCounts
{
    /// @brief Candidates with a valid version.
    std::size_t versions = 0;
    /// @brief Pre-releases left out.
    std::size_t prereleases = 0;
    /// @brief Versions outside the series.
    std::size_t other_series = 0;
    /// @brief Versions other than the pinned one.
    std::size_t not_pinned = 0;
    /// @brief Releases without a usable file.
    std::size_t without_file = 0;
    /// @brief Newest version seen, whatever was left out.
    std::string newest;
};

/// @brief Explains why no release of a recipe fits.
/// @param recipe Recipe with a source table.
/// @param counts What was seen and left out.
/// @return The message.
/// @throws std::bad_alloc If memory runs out.
std::string no_release_message(const core::CustomRecipe &recipe, const SkipCounts &counts)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    std::string message = "No release of '" + recipe.id + "' fits its " +
                          std::string(core::custom_source_type_name(source.type)) + " source: ";
    if (counts.versions == 0)
        return message + "no " +
               (source.type == core::CustomSourceType::Git ||
                        source.type == core::CustomSourceType::GitHub
                    ? std::string("tag gives a version (set tag_pattern)")
                    : std::string("file name gives a version (set file_pattern)"));
    message += std::to_string(counts.versions) + " versions found (newest " + counts.newest + ")";
    if (counts.prereleases > 0)
        message += ", " + std::to_string(counts.prereleases) +
                   " pre-releases left out (prerelease = true accepts them)";
    if (counts.other_series > 0)
        message +=
            ", " + std::to_string(counts.other_series) + " not in the series " + source.series;
    if (counts.not_pinned > 0)
        message += ", " + std::to_string(counts.not_pinned) + " other than the pinned version " +
                   recipe.version;
    if (counts.without_file > 0)
        message += ", " + std::to_string(counts.without_file) +
                   " without a source file (set file_pattern)";
    return message;
}

/// @brief Splits an `<algorithm>:<hex>` checksum into the fields of an artifact.
/// @param checksum Checksum such as `sha256:...` or `md5:...`, or empty.
/// @param artifact Receives `hash_algo` and `checksum`.
/// @throws std::bad_alloc If memory runs out.
void set_artifact_checksum(std::string_view checksum, core::SourceArtifact &artifact)
{
    const std::size_t colon = checksum.find(':');
    if (colon == std::string_view::npos)
        return;
    artifact.hash_algo = std::string(checksum.substr(0, colon));
    artifact.checksum = std::string(checksum.substr(colon + 1));
}
} // namespace

UpstreamChoice select_upstream_release(const core::CustomRecipe &recipe,
                                       const std::vector<UpstreamCandidate> &candidates)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    // A branch head's version (`git.<commit>`) is no release number: hexadecimal digits such as
    // `a1` would read as a pre-release word.
    const bool follows_branch = !source.branch.empty();
    const UpstreamCandidate *best = nullptr;
    UpstreamFile best_file;
    SkipCounts counts;
    for (const UpstreamCandidate &candidate : candidates)
    {
        if (!core::is_valid_upstream_version(candidate.version))
            continue;
        ++counts.versions;
        if (counts.newest.empty() || core::compare_versions(candidate.version, counts.newest) > 0)
            counts.newest = candidate.version;
        if (!source.prerelease && !follows_branch &&
            (candidate.prerelease || core::is_prerelease_version(candidate.version)))
        {
            ++counts.prereleases;
            continue;
        }
        if (!source.series.empty() && !core::version_in_series(candidate.version, source.series))
        {
            ++counts.other_series;
            continue;
        }
        if (!recipe.version.empty() &&
            core::compare_versions(candidate.version, recipe.version) != 0)
        {
            ++counts.not_pinned;
            continue;
        }
        std::optional<UpstreamFile> file = release_file(recipe, candidate);
        if (!file)
        {
            ++counts.without_file;
            continue;
        }
        if (best == nullptr || core::compare_versions(candidate.version, best->version) > 0)
        {
            best = &candidate;
            best_file = std::move(*file);
        }
    }
    if (best == nullptr)
        throw std::runtime_error(no_release_message(recipe, counts));
    return {.candidate = *best, .file = std::move(best_file)};
}

core::CustomRelease download_custom_release(const core::CustomRecipe &recipe,
                                            const UpstreamChoice &choice,
                                            const SourceFetchOptions &options,
                                            const SourceFetchHooks &hooks,
                                            const std::filesystem::path &source_cache_dir,
                                            const ReleaseInspector &inspect)
{
    const std::string &filename = choice.file.name;
    if (!is_safe_source_filename(filename))
        throw std::runtime_error("The source file name '" + filename + "' of '" + recipe.id +
                                 "' cannot name a file in the sources directory");
    core::SourceArtifact artifact;
    artifact.url = choice.file.url;
    artifact.filename = filename;
    set_artifact_checksum(choice.file.checksum, artifact);
    const ArtifactGroup group = {&artifact};
    const PrivateTempDirectory directory;
    const std::filesystem::path part = directory.path() / filename;
    const SourceFetchResult fetched =
        fetch_source_file(filename, group, part, options, hooks, "[CUSTOM]");
    if (!fetched.ok)
        throw std::runtime_error("Unable to download " + filename + " of '" + recipe.id +
                                 "': " + fetched.failures);
    core::CustomRelease release;
    release.version = choice.candidate.version;
    release.tag = choice.candidate.tag;
    release.commit = choice.candidate.commit;
    release.url = choice.file.url;
    release.filename = filename;
    release.sha256 = file_digest(part, "sha256");
    std::error_code size_error;
    const auto downloaded = std::filesystem::file_size(part, size_error);
    if (size_error)
        throw std::runtime_error("Unable to measure the downloaded " + filename + " of '" +
                                 recipe.id + "': " + size_error.message());
    release.size = downloaded;
    release.upstream_checksum = choice.file.checksum;
    release.source_key = core::custom_source_key(core::tracked_source(recipe), recipe.version);
    release.resolved_at = utc_now();
    if (inspect)
        inspect(part);
    if (!source_cache_dir.empty())
    {
        std::error_code create_error;
        std::filesystem::create_directories(source_cache_dir, create_error);
        if (create_error && !std::filesystem::is_directory(source_cache_dir))
            throw std::runtime_error("Unable to create the source cache directory " +
                                     source_cache_dir.string() + ": " + create_error.message());
        copy_file_atomically(part, source_cache_dir / filename);
    }
    return release;
}

} // namespace alfs::runner
