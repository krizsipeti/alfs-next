#include "alfs/core/CustomSource.hpp"
#include "alfs/core/FirmwareSettings.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/core/UpstreamVersion.hpp"
#include "alfs/runner/UpstreamReleases.hpp"

#include <nlohmann/json.hpp>
#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::runner
{

namespace
{
/// @brief Seconds `git ls-remote` may run before it is stopped.
constexpr std::chrono::seconds kListTimeout{60};

/// @brief Connect timeout of the page, feed, and API downloads, in seconds.
constexpr long kTextConnectTimeout = 30;

/// @brief Extra attempts of the page, feed, and API downloads.
constexpr int kTextRetries = 2;

/// @brief Hexadecimal digits of a commit in a branch version (`git.<digits>`).
constexpr std::size_t kBranchVersionDigits = 12;

/// @brief Lowers the case of an ASCII text.
/// @param text Text.
/// @return The text with `A`-`Z` lowered.
/// @throws std::bad_alloc If memory runs out.
std::string lower_text(std::string_view text)
{
    std::string lowered(text);
    std::ranges::transform(lowered, lowered.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return lowered;
}

/// @brief Reads the version of a tag with the recipe's pattern or the default rules.
/// @param tag Tag name.
/// @param pattern The source's `tag_pattern`, or empty.
/// @param names Package names a tag may start with.
/// @return A valid version, or no value.
/// @throws std::regex_error If the pattern is invalid (recipes are checked when read).
std::optional<std::string> tag_version(std::string_view tag, const std::string &pattern,
                                       const std::vector<std::string> &names)
{
    std::optional<std::string> version = pattern.empty() ? core::version_from_tag(tag, names)
                                                         : core::version_from_pattern(tag, pattern);
    if (version && !core::is_valid_upstream_version(*version))
        return std::nullopt;
    return version;
}

/// @brief Reads the version of a file name with the recipe's pattern or the default rules.
/// @param name File name.
/// @param pattern The source's `file_pattern`, or empty.
/// @param names Package names a file may start with.
/// @return A valid version, or no value.
/// @throws std::regex_error If the pattern is invalid (recipes are checked when read).
std::optional<std::string> file_version(std::string_view name, const std::string &pattern,
                                        const std::vector<std::string> &names)
{
    std::optional<std::string> version = pattern.empty()
                                             ? core::version_from_filename(name, names)
                                             : core::version_from_pattern(name, pattern);
    if (version && !core::is_valid_upstream_version(*version))
        return std::nullopt;
    return version;
}

/// @brief Tells whether a URL can be downloaded and recorded in the lock as it is.
/// @param url Absolute URL.
/// @return True for an `https://`, `http://`, or `ftp://` URL of printable ASCII characters
///         without spaces.
/// @throws None.
bool is_plain_download_url(std::string_view url)
{
    return (url.starts_with("https://") || url.starts_with("http://") ||
            url.starts_with("ftp://")) &&
           std::ranges::all_of(url, [](char ch) { return ch > ' ' && ch < '\x7f'; });
}

/// @brief Tells whether a tag name can go into an archive URL as it is.
/// @param tag Tag name.
/// @return True for letters, digits, `.`, `_`, `+`, `-`, and `/`, starting with a letter or
///         digit, without `..`.
/// @throws None.
bool is_plain_tag(std::string_view tag)
{
    if (tag.empty() || std::isalnum(static_cast<unsigned char>(tag.front())) == 0 ||
        tag.find("..") != std::string_view::npos)
        return false;
    return std::ranges::all_of(tag,
                               [](char ch)
                               {
                                   return std::isalnum(static_cast<unsigned char>(ch)) != 0 ||
                                          std::string_view("._+-/").find(ch) !=
                                              std::string_view::npos;
                               });
}

/// @brief Collects release files by version, keeping the order versions first appear in.
class CandidateCollector
{
public:
    /// @brief Adds a file to the candidate of its version.
    /// @param version Version of the file.
    /// @param file The file; a second file of the same name is ignored.
    /// @throws std::bad_alloc If memory runs out.
    void add(const std::string &version, UpstreamFile file)
    {
        auto [entry, inserted] = index_.try_emplace(version, candidates_.size());
        if (inserted)
        {
            UpstreamCandidate candidate;
            candidate.version = version;
            candidates_.push_back(std::move(candidate));
        }
        std::vector<UpstreamFile> &files = candidates_.at(entry->second).files;
        if (std::ranges::none_of(files, [&](const UpstreamFile &known)
                                 { return known.name == file.name; }))
            files.push_back(std::move(file));
    }

    /// @brief Hands out the candidates.
    /// @return Candidates in the order their versions first appeared.
    /// @throws None.
    [[nodiscard]] std::vector<UpstreamCandidate> take() { return std::move(candidates_); }

private:
    std::vector<UpstreamCandidate> candidates_;
    std::map<std::string, std::size_t> index_;
};

/// @brief Returns the last path component of a URL, without query or fragment.
/// @param url Absolute URL.
/// @return The file name, or empty when the URL ends in `/`.
/// @throws std::bad_alloc If memory runs out.
std::string url_file_name(std::string_view url)
{
    const std::size_t end = url.find_first_of("?#");
    const std::string_view path = url.substr(0, end);
    const std::size_t slash = path.find_last_of('/');
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

/// @brief Returns the `scheme://host[:port]` start of a URL.
/// @param url Absolute URL.
/// @return The origin, or empty when @p url has no `://`.
/// @throws std::bad_alloc If memory runs out.
std::string url_origin(std::string_view url)
{
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos)
        return {};
    const std::size_t path_start = url.find('/', scheme_end + 3);
    return std::string(url.substr(0, path_start));
}

/// @brief Removes `.` and `..` segments from the path of an absolute URL.
/// @param origin `scheme://host` part.
/// @param path Path starting with `/`.
/// @return The URL with a normalized path.
/// @throws std::bad_alloc If memory runs out.
std::string normalize_url_path(const std::string &origin, std::string_view path)
{
    std::vector<std::string_view> segments;
    std::size_t start = 1;
    while (start <= path.size())
    {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view segment = path.substr(start, end - start);
        if (segment == "..")
        {
            if (!segments.empty())
                segments.pop_back();
        }
        else if (segment != ".")
            segments.push_back(segment);
        start = end + 1;
    }
    std::string url = origin;
    for (const std::string_view segment : segments)
    {
        url += '/';
        url += segment;
    }
    if (path.ends_with('/') && !url.ends_with('/'))
        url += '/';
    return url;
}

/// @brief Encodes the characters of a URL path that may not appear in it as they are.
/// @param path Path such as `/minidlna/1.3.3/minidlna-1.3.3.tar.gz`.
/// @return The path with other characters than letters, digits, `/._~+-` as `%XX`.
/// @throws std::bad_alloc If memory runs out.
std::string encode_url_path(std::string_view path)
{
    std::string encoded;
    for (const char ch : path)
    {
        if (std::isalnum(static_cast<unsigned char>(ch)) != 0 ||
            std::string_view("/._~+-").find(ch) != std::string_view::npos)
        {
            encoded += ch;
            continue;
        }
        std::array<char, 4> escape{};
        static_cast<void>(std::snprintf(escape.data(), escape.size(), "%%%02X",
                                        static_cast<unsigned int>(static_cast<unsigned char>(ch))));
        encoded += escape.data();
    }
    return encoded;
}

/// @brief Reads the assets of one GitHub release.
/// @param release Release object of the API answer.
/// @return The assets with a name and an http(s) URL, and their SHA-256 digests.
/// @throws std::bad_alloc If memory runs out.
std::vector<UpstreamFile> github_assets(const nlohmann::json &release)
{
    std::vector<UpstreamFile> files;
    const auto assets = release.find("assets");
    if (assets == release.end() || !assets->is_array())
        return files;
    for (const nlohmann::json &asset : *assets)
    {
        UpstreamFile file;
        file.name = core::json_string(asset, "name");
        file.url = core::json_string(asset, "browser_download_url");
        if (file.name.empty() || !is_plain_download_url(file.url))
            continue;
        const std::string digest = core::json_string(asset, "digest");
        if (digest.starts_with("sha256:") &&
            core::is_sha256_hex(std::string_view(digest).substr(7)))
            file.checksum = "sha256:" + lower_text(std::string_view(digest).substr(7));
        files.push_back(std::move(file));
    }
    return files;
}

/// @brief Returns the URL of a SourceForge project feed.
/// @param source Source with the project and folder.
/// @param endpoints Base URLs.
/// @return `<sourceforge>/projects/<project>/rss?path=/<path>&limit=500`.
/// @throws std::bad_alloc If memory runs out.
std::string sourceforge_feed_url(const core::CustomSource &source,
                                 const UpstreamEndpoints &endpoints)
{
    std::string path = source.path;
    while (path.starts_with('/'))
        path.erase(0, 1);
    return endpoints.sourceforge + "/projects/" + source.project +
           "/rss?path=" + encode_url_path("/" + path) + "&limit=500";
}
} // namespace

std::vector<FirmwareRef> list_git_refs(const std::string &url)
{
    core::SubprocessRequest request;
    request.argv = {"git", "ls-remote", "--heads", "--tags", "--", url};
    // No prompts, and no transport that runs programs (ext::) or connects elsewhere.
    request.environment = {"GIT_TERMINAL_PROMPT=0", "GIT_ASKPASS=/bin/false", "LC_ALL=C",
                           "GIT_ALLOW_PROTOCOL=file:git:http:https"};
    request.timeout = kListTimeout;
    const core::SubprocessResult result = core::run_subprocess(request);
    if (!result.start_error.empty())
        throw std::runtime_error("Unable to run git to list the tags of " + url + ": " +
                                 result.start_error);
    if (result.timed_out || result.exit_code != 0)
    {
        std::string detail = result.output;
        while (!detail.empty() && (detail.back() == '\n' || detail.back() == ' '))
            detail.pop_back();
        const std::size_t last_line = detail.find_last_of('\n');
        if (last_line != std::string::npos)
            detail.erase(0, last_line + 1);
        throw std::runtime_error(
            "Unable to list the tags of " + url +
            (result.timed_out ? " (timed out)" : (detail.empty() ? "" : ": " + detail)));
    }
    return parse_firmware_refs(result.output);
}

std::vector<UpstreamCandidate> git_tag_candidates(const std::vector<FirmwareRef> &refs,
                                                  const core::CustomRecipe &recipe)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    const std::string name = core::repository_name(source.url);
    const bool follow_branch = !source.branch.empty();
    const std::string url_template =
        !source.archive.empty() ? source.archive
                                : core::default_archive_template(source.url, follow_branch);
    std::vector<UpstreamCandidate> candidates;
    if (follow_branch)
    {
        const auto branch = std::ranges::find_if(refs, [&](const FirmwareRef &ref)
                                                 { return !ref.tag && ref.name == source.branch; });
        if (branch == refs.end())
            throw std::runtime_error("Branch '" + source.branch + "' is not in " + source.url);
        UpstreamCandidate candidate;
        candidate.commit = branch->commit;
        candidate.version = "git." + branch->commit.substr(0, kBranchVersionDigits);
        candidate.archive_url = core::expand_archive_template(url_template, "", candidate.version,
                                                              branch->commit, name);
        candidates.push_back(std::move(candidate));
        return candidates;
    }
    const std::vector<std::string> names = core::custom_package_names(recipe);
    for (const FirmwareRef &ref : refs)
    {
        if (!ref.tag || !is_plain_tag(ref.name))
            continue;
        const std::optional<std::string> version = tag_version(ref.name, source.tag_pattern, names);
        if (!version)
            continue;
        UpstreamCandidate candidate;
        candidate.version = *version;
        candidate.tag = ref.name;
        candidate.commit = ref.commit;
        candidate.archive_url =
            core::expand_archive_template(url_template, ref.name, *version, ref.commit, name);
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

std::vector<UpstreamCandidate> github_release_candidates(std::string_view releases_json,
                                                         const core::CustomRecipe &recipe,
                                                         const UpstreamEndpoints &endpoints)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    const nlohmann::json document = nlohmann::json::parse(releases_json, nullptr, false);
    if (document.is_discarded())
        throw std::runtime_error("GitHub's answer about the releases of " + source.repo +
                                 " is not JSON");
    if (!document.is_array())
    {
        const std::string message = core::json_string(document, "message");
        throw std::runtime_error("GitHub did not list the releases of " + source.repo +
                                 (message.empty() ? std::string() : ": " + message));
    }
    const std::vector<std::string> names = core::custom_package_names(recipe);
    std::vector<UpstreamCandidate> candidates;
    for (const nlohmann::json &release : document)
    {
        if (!release.is_object() || core::json_bool(release, "draft"))
            continue;
        const std::string tag = core::json_string(release, "tag_name");
        if (!is_plain_tag(tag))
            continue;
        const std::optional<std::string> version = tag_version(tag, source.tag_pattern, names);
        if (!version)
            continue;
        UpstreamCandidate candidate;
        candidate.version = *version;
        candidate.tag = tag;
        candidate.prerelease = core::json_bool(release, "prerelease");
        candidate.files = github_assets(release);
        candidate.archive_url =
            endpoints.github_web + "/" + source.repo + "/archive/refs/tags/" + tag + ".tar.gz";
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

std::vector<std::string> html_links(std::string_view html)
{
    std::vector<std::string> links;
    const std::string lowered = lower_text(html);
    std::size_t position = 0;
    while ((position = lowered.find("href", position)) != std::string::npos)
    {
        const bool attribute_start =
            position > 0 && std::isspace(static_cast<unsigned char>(lowered[position - 1])) != 0;
        position += 4;
        std::size_t index = position;
        while (index < html.size() && std::isspace(static_cast<unsigned char>(html[index])) != 0)
            ++index;
        if (!attribute_start || index >= html.size() || html[index] != '=')
            continue;
        ++index;
        while (index < html.size() && std::isspace(static_cast<unsigned char>(html[index])) != 0)
            ++index;
        if (index >= html.size())
            break;
        std::size_t end = 0;
        if (html[index] == '"' || html[index] == '\'')
        {
            const char quote = html[index++];
            end = html.find(quote, index);
            if (end == std::string_view::npos)
                break;
        }
        else
        {
            end = index;
            while (end < html.size() && std::isspace(static_cast<unsigned char>(html[end])) == 0 &&
                   html[end] != '>')
                ++end;
        }
        std::string link(html.substr(index, end - index));
        for (std::size_t amp = link.find("&amp;"); amp != std::string::npos;
             amp = link.find("&amp;", amp + 1))
            link.replace(amp, 5, "&");
        links.push_back(std::move(link));
        position = end;
    }
    return links;
}

std::string resolve_link(std::string_view page_url, std::string_view link)
{
    while (!link.empty() && std::isspace(static_cast<unsigned char>(link.front())) != 0)
        link.remove_prefix(1);
    while (!link.empty() && std::isspace(static_cast<unsigned char>(link.back())) != 0)
        link.remove_suffix(1);
    link = link.substr(0, link.find('#'));
    if (link.empty())
        return {};
    const std::size_t scheme_end = link.find("://");
    const std::size_t first_special = link.find_first_of(":/?");
    if (scheme_end != std::string_view::npos && scheme_end == first_special)
    {
        const std::string scheme = lower_text(link.substr(0, scheme_end));
        return scheme == "https" || scheme == "http" || scheme == "ftp" ? std::string(link)
                                                                        : std::string();
    }
    if (first_special != std::string_view::npos && link[first_special] == ':')
        return {}; // mailto:, javascript:, data:, ...
    const std::string origin = url_origin(page_url);
    if (origin.empty())
        return {};
    if (link.starts_with("//"))
        return std::string(page_url.substr(0, page_url.find("://") + 1)) + std::string(link);
    // The query is kept as it is; only the path is resolved and normalized.
    const std::string_view query_free = link.substr(0, link.find('?'));
    const std::string_view query = link.substr(query_free.size());
    std::string resolved;
    if (link.starts_with('/'))
        resolved = normalize_url_path(origin, query_free);
    else
    {
        std::string_view page_path = page_url.substr(origin.size());
        page_path = page_path.substr(0, page_path.find_first_of("?#"));
        if (page_path.empty())
            page_path = "/";
        const std::string directory(page_path.substr(0, page_path.find_last_of('/') + 1));
        resolved = normalize_url_path(origin, directory + std::string(query_free));
    }
    resolved += query;
    return resolved;
}

std::vector<UpstreamCandidate> html_file_candidates(std::string_view html,
                                                    std::string_view page_url,
                                                    const core::CustomRecipe &recipe)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    const std::vector<std::string> names = core::custom_package_names(recipe);
    CandidateCollector collector;
    for (const std::string &link : html_links(html))
    {
        const std::string url = resolve_link(page_url, link);
        if (!is_plain_download_url(url))
            continue;
        std::string name = url_file_name(url);
        if (name.empty())
            continue;
        const std::optional<std::string> version = file_version(name, source.file_pattern, names);
        if (!version)
            continue;
        collector.add(*version, UpstreamFile{.name = std::move(name), .url = url, .checksum = {}});
    }
    return collector.take();
}

std::vector<UpstreamCandidate> sourceforge_file_candidates(std::string_view rss,
                                                           const core::CustomRecipe &recipe,
                                                           const UpstreamEndpoints &endpoints)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    pugi::xml_document document;
    if (!document.load_buffer(rss.data(), rss.size()))
        throw std::runtime_error("The SourceForge feed of " + source.project + " is not valid XML");
    std::string prefix = "/" + source.path;
    while (prefix.size() > 1 && prefix.ends_with('/'))
        prefix.pop_back();
    if (prefix.size() > 1)
        prefix += '/';
    const std::vector<std::string> names = core::custom_package_names(recipe);
    CandidateCollector collector;
    for (const pugi::xml_node item : document.child("rss").child("channel").children("item"))
    {
        std::string title = item.child_value("title");
        while (!title.empty() && std::isspace(static_cast<unsigned char>(title.back())) != 0)
            title.pop_back();
        while (!title.empty() && std::isspace(static_cast<unsigned char>(title.front())) != 0)
            title.erase(0, 1);
        if (!title.starts_with(prefix) || title.ends_with('/') ||
            title.find("..") != std::string::npos)
            continue;
        std::string name = title.substr(title.find_last_of('/') + 1);
        const std::optional<std::string> version = file_version(name, source.file_pattern, names);
        if (!version)
            continue;
        UpstreamFile file;
        file.name = std::move(name);
        file.url =
            endpoints.sourceforge_downloads + "/project/" + source.project + encode_url_path(title);
        const pugi::xml_node hash = item.child("media:content").child("media:hash");
        const std::string md5 = lower_text(hash.text().as_string());
        if (std::string_view(hash.attribute("algo").as_string()) == "md5" && md5.size() == 32 &&
            std::ranges::all_of(md5, [](unsigned char ch) { return std::isxdigit(ch) != 0; }))
            file.checksum = "md5:" + md5;
        collector.add(*version, std::move(file));
    }
    return collector.take();
}

std::vector<UpstreamCandidate> list_upstream_candidates(const core::CustomRecipe &recipe,
                                                        const UpstreamAccess &access)
{
    const core::CustomSource &source = core::tracked_source(recipe);
    const TextFetcher fetch_text = access.fetch_text
                                       ? access.fetch_text
                                       : http_text_fetcher(kTextConnectTimeout, kTextRetries,
                                                            access.endpoints.github_api);
    switch (source.type)
    {
    case core::CustomSourceType::Git:
    {
        const std::vector<FirmwareRef> refs =
            access.list_refs ? access.list_refs(source.url) : list_git_refs(source.url);
        return git_tag_candidates(refs, recipe);
    }
    case core::CustomSourceType::GitHub:
        return github_release_candidates(fetch_text(access.endpoints.github_api + "/repos/" +
                                                    source.repo + "/releases?per_page=100"),
                                         recipe, access.endpoints);
    case core::CustomSourceType::Html:
        return html_file_candidates(fetch_text(source.url), source.url, recipe);
    case core::CustomSourceType::SourceForge:
        return sourceforge_file_candidates(
            fetch_text(sourceforge_feed_url(source, access.endpoints)), recipe, access.endpoints);
    }
    return {};
}

} // namespace alfs::runner
