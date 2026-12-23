#include "alfs/core/CustomSource.hpp"

#include "alfs/core/Config.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/UpstreamVersion.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief A Git URL split into its host and path.
struct UrlParts
{
    /// @brief Host name in lower case, such as `github.com`.
    std::string host;
    /// @brief Path components without a trailing `.git`.
    std::vector<std::string> components;
};

/// @brief Splits an `https://` or `http://` URL into its host and path components.
/// @param url URL to split.
/// @return The parts; an empty host when the URL is not an HTTP(S) URL.
/// @throws std::bad_alloc If memory runs out.
UrlParts split_http_url(std::string_view url)
{
    UrlParts parts;
    std::string_view rest;
    if (url.starts_with("https://"))
        rest = url.substr(8);
    else if (url.starts_with("http://"))
        rest = url.substr(7);
    else
        return parts;
    const std::size_t slash = rest.find('/');
    const std::string_view host = rest.substr(0, slash);
    if (host.find_first_of("@:?#") != std::string_view::npos)
        return parts;
    for (const char ch : host)
        parts.host.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    std::string_view path =
        slash == std::string_view::npos ? std::string_view() : rest.substr(slash);
    while (!path.empty())
    {
        path.remove_prefix(1);
        const std::size_t next = path.find('/');
        const std::string_view component = path.substr(0, next);
        if (!component.empty())
            parts.components.emplace_back(component);
        path = next == std::string_view::npos ? std::string_view() : path.substr(next);
    }
    if (!parts.components.empty() && parts.components.back().ends_with(".git"))
        parts.components.back().resize(parts.components.back().size() - 4);
    return parts;
}

/// @brief Tells whether a path component is safe to put into a URL template.
/// @param component Component such as an owner or repository name.
/// @return True for letters, digits, `.`, `_`, and `-`, not starting with `.` or `-`.
/// @throws None.
bool is_plain_component(std::string_view component)
{
    if (component.empty() || component.front() == '.' || component.front() == '-')
        return false;
    return std::ranges::all_of(component,
                               [](char ch)
                               {
                                   return std::isalnum(static_cast<unsigned char>(ch)) != 0 ||
                                          ch == '.' || ch == '_' || ch == '-';
                               });
}

/// @brief Joins path components with `/`.
/// @param components Components.
/// @return The joined path.
/// @throws std::bad_alloc If memory runs out.
std::string join_components(const std::vector<std::string> &components)
{
    std::string joined;
    for (const std::string &component : components)
    {
        if (!joined.empty())
            joined += '/';
        joined += component;
    }
    return joined;
}

/// @brief Tells whether a Git URL has a scheme or form `custom-update` reads.
/// @param url Repository URL.
/// @return True for `https://`, `http://`, `git://`, or an absolute path.
/// @throws None.
bool is_supported_git_url(std::string_view url)
{
    if (url.empty() || url.find_first_of(" \t\r\n") != std::string_view::npos)
        return false;
    return url.starts_with("https://") || url.starts_with("http://") || url.starts_with("git://") ||
           (url.starts_with('/') && url.find("..") == std::string_view::npos);
}

/// @brief Tells whether a release series is made of numbers separated by dots.
/// @param series Series such as `2` or `2.30`.
/// @return True when it is well formed.
/// @throws None.
bool is_valid_series(std::string_view series)
{
    if (series.empty() || series.front() == '.' || series.back() == '.' ||
        series.find("..") != std::string_view::npos)
        return false;
    return std::ranges::all_of(
        series,
        [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0 || ch == '.'; });
}

/// @brief Adds a problem for every setting the source type does not use.
/// @param source Source settings.
/// @param allowed Names of the settings the type uses.
/// @param problems Receives the messages.
/// @throws std::bad_alloc If memory runs out.
void check_unused_settings(const CustomSource &source, const std::vector<std::string_view> &allowed,
                           std::vector<std::string> &problems)
{
    const std::vector<std::pair<std::string_view, const std::string *>> settings = {
        {"url", &source.url},
        {"repo", &source.repo},
        {"project", &source.project},
        {"path", &source.path},
        {"branch", &source.branch},
        {"tag_pattern", &source.tag_pattern},
        {"file_pattern", &source.file_pattern},
        {"archive", &source.archive}};
    for (const auto &[name, value] : settings)
    {
        if (!value->empty() && std::ranges::find(allowed, name) == allowed.end())
            problems.push_back("'" + std::string(name) + "' does not apply to a '" +
                               std::string(custom_source_type_name(source.type)) + "' source");
    }
}

/// @brief Checks the settings of a `git` source.
/// @param source Source settings.
/// @param pinned_version Pinned version, or empty.
/// @param problems Receives the messages.
/// @throws std::bad_alloc If memory runs out.
void check_git_source(const CustomSource &source, std::string_view pinned_version,
                      std::vector<std::string> &problems)
{
    check_unused_settings(source, {"url", "branch", "tag_pattern", "archive"}, problems);
    if (!is_supported_git_url(source.url))
        problems.emplace_back("'url' must be an https://, http://, or git:// repository URL or "
                              "the absolute path of a local repository");
    if (!source.branch.empty())
    {
        if (!is_valid_book_revision(source.branch))
            problems.push_back("'branch' '" + source.branch + "' is not a valid branch name");
        if (!source.tag_pattern.empty() || !source.series.empty() || source.prerelease ||
            !pinned_version.empty())
            problems.emplace_back("'branch' follows the newest commit, so 'tag_pattern', "
                                  "'series', 'prerelease', and a pinned 'version' do not apply");
    }
    if (source.archive.empty() && is_supported_git_url(source.url) &&
        default_archive_template(source.url, !source.branch.empty()).empty())
        problems.emplace_back("'archive' (the URL template of a source archive, such as "
                              "'https://example.org/foo-{version}.tar.xz') is needed for "
                              "repositories outside GitHub, GitLab, and Codeberg");
}

/// @brief Checks the settings of a `github`, `html`, or `sourceforge` source.
/// @param source Source settings.
/// @param problems Receives the messages.
/// @throws std::bad_alloc If memory runs out.
void check_release_source(const CustomSource &source, std::vector<std::string> &problems)
{
    switch (source.type)
    {
    case CustomSourceType::GitHub:
    {
        check_unused_settings(source, {"repo", "tag_pattern", "file_pattern"}, problems);
        const std::size_t slash = source.repo.find('/');
        if (slash == std::string::npos || !is_plain_component(source.repo.substr(0, slash)) ||
            !is_plain_component(source.repo.substr(slash + 1)))
            problems.emplace_back("'repo' must be the 'owner/name' of a GitHub repository");
        break;
    }
    case CustomSourceType::Html:
        check_unused_settings(source, {"url", "file_pattern"}, problems);
        if (!source.url.starts_with("https://") && !source.url.starts_with("http://"))
            problems.emplace_back("'url' must be the https:// or http:// address of the page "
                                  "that lists the release files");
        break;
    case CustomSourceType::SourceForge:
        check_unused_settings(source, {"project", "path", "file_pattern"}, problems);
        if (!is_plain_component(source.project))
            problems.emplace_back("'project' must be a SourceForge project name");
        if (source.path.find("..") != std::string::npos ||
            !std::ranges::all_of(source.path,
                                 [](char ch)
                                 {
                                     return std::isalnum(static_cast<unsigned char>(ch)) != 0 ||
                                            std::string_view("._+-/ ").find(ch) !=
                                                std::string_view::npos;
                                 }))
            problems.emplace_back("'path' must be a folder of the project's files");
        break;
    case CustomSourceType::Git:
        break;
    }
}
/// @brief Turns an scp-like Git address into an https:// URL.
/// @param address Address such as `git@github.com:owner/name.git`.
/// @return `https://github.com/owner/name.git`, or @p address unchanged when it has
///         another form.
/// @throws std::bad_alloc If memory runs out.
std::string https_address(std::string_view address)
{
    constexpr std::string_view kScpPrefix = "git@";
    if (address.starts_with(kScpPrefix))
    {
        const std::string_view rest = address.substr(kScpPrefix.size());
        const std::size_t colon = rest.find(':');
        if (colon != std::string_view::npos && colon > 0 &&
            rest.substr(0, colon).find('/') == std::string_view::npos)
            return "https://" + std::string(rest.substr(0, colon)) + "/" +
                   std::string(rest.substr(colon + 1));
    }
    return std::string(address);
}

/// @brief Removes the port from the host of an http(s) URL.
/// @param url URL such as `http://127.0.0.1:8080/files/`.
/// @return The URL without `:<digits>` after the host; @p url unchanged when it has none.
/// @throws std::bad_alloc If memory runs out.
std::string without_port(std::string_view url)
{
    const std::size_t scheme = url.find("://");
    if (scheme == std::string_view::npos)
        return std::string(url);
    const std::size_t start = scheme + 3;
    const std::string_view authority = url.substr(start, url.find('/', start) - start);
    const std::size_t colon = authority.rfind(':');
    if (colon == std::string_view::npos || colon + 1 == authority.size() ||
        !std::ranges::all_of(authority.substr(colon + 1), [](char ch)
                             { return std::isdigit(static_cast<unsigned char>(ch)) != 0; }))
        return std::string(url);
    return std::string(url.substr(0, start + colon)) +
           std::string(url.substr(start + authority.size()));
}

/// @brief Returns the package name of a source archive's file name.
/// @param filename File name such as `QMPlay2-src-24.06.16.tar.xz`.
/// @return The part before the first `-` or `_` followed by a digit (`QMPlay2-src`), or the
///         name without its archive suffix when there is none.
/// @throws std::bad_alloc If memory runs out.
std::string archive_package_name(std::string_view filename)
{
    const std::string_view stem =
        filename.substr(0, filename.size() - source_archive_suffix(filename).size());
    for (std::size_t index = 1; index + 1 < stem.size(); ++index)
    {
        if ((stem[index] == '-' || stem[index] == '_') &&
            std::isdigit(static_cast<unsigned char>(stem[index + 1])) != 0)
            return std::string(stem.substr(0, index));
    }
    return std::string(stem);
}

/// @brief Makes a guess from a source and the name the address gives.
/// @param source Source read from the address.
/// @param name Project, repository, or file name; empty for none.
/// @return The guess, with the ID when the lower-case name is a valid package ID.
/// @throws std::bad_alloc If memory runs out.
CustomSourceGuess make_guess(CustomSource source, std::string_view name)
{
    CustomSourceGuess guess{.source = std::move(source), .id = {}, .name = std::string(name)};
    for (const char ch : name)
        guess.id.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (!is_valid_custom_package_id(guess.id))
        guess.id.clear();
    return guess;
}

/// @brief Reads a GitHub repository from the path of one of its pages.
/// @param parts Host and path components of the address.
/// @param address Address as given, for messages.
/// @return A `github` source.
/// @throws std::runtime_error If the path names no repository.
CustomSourceGuess github_guess(const UrlParts &parts, std::string_view address)
{
    if (parts.components.size() < 2 || !is_plain_component(parts.components[0]) ||
        !is_plain_component(parts.components[1]))
        throw std::runtime_error(
            "'" + std::string(address) +
            "' names no GitHub repository (https://github.com/<owner>/<name>)");
    CustomSource source;
    source.type = CustomSourceType::GitHub;
    source.repo = parts.components[0] + "/" + parts.components[1];
    return make_guess(std::move(source), parts.components[1]);
}

/// @brief Reads a GitLab project or a Codeberg repository from the path of one of its pages.
/// @param parts Host and path components of the address.
/// @param address Address as given, for messages.
/// @return A `git` source with the repository's `.git` URL.
/// @throws std::runtime_error If the path names no repository.
CustomSourceGuess git_host_guess(const UrlParts &parts, std::string_view address)
{
    std::vector<std::string> path = parts.components;
    if (parts.host == "codeberg.org")
        path.resize(std::min<std::size_t>(path.size(), 2));
    else // GitLab puts the pages of a project after "/-/".
        path.erase(std::ranges::find(path, "-"), path.end());
    if (path.size() < 2 || !std::ranges::all_of(path, [](const std::string &component)
                                                { return is_plain_component(component); }))
        throw std::runtime_error("'" + std::string(address) + "' names no repository of " +
                                 parts.host);
    CustomSource source;
    source.type = CustomSourceType::Git;
    source.url = "https://" + parts.host + "/" + join_components(path) + ".git";
    return make_guess(std::move(source), path.back());
}

/// @brief Reads a SourceForge project and folder from the path of a page or download.
/// @param parts Host and path components of the address.
/// @param address Address as given, for messages.
/// @return A `sourceforge` source.
/// @throws std::runtime_error If the path names no project.
CustomSourceGuess sourceforge_guess(const UrlParts &parts, std::string_view address)
{
    const std::vector<std::string> &components = parts.components;
    std::size_t first = 0;
    std::size_t folder = 0;
    if (parts.host == "downloads.sourceforge.net")
    {
        first = !components.empty() && components[0] == "project" ? 1 : 0;
        folder = first + 1;
    }
    else if (components.size() >= 2 && (components[0] == "projects" || components[0] == "p"))
    {
        first = 1;
        folder = components.size() >= 3 && components[2] == "files" ? 3 : components.size();
    }
    else
        first = components.size();
    if (first >= components.size() || !is_plain_component(components[first]))
        throw std::runtime_error("'" + std::string(address) +
                                 "' names no SourceForge project "
                                 "(https://sourceforge.net/projects/<project>/)");
    const std::size_t start = std::min(folder, components.size());
    std::vector<std::string> path(components.begin() + static_cast<std::ptrdiff_t>(start),
                                  components.end());
    if (!path.empty() && path.back() == "download")
        path.pop_back();
    std::string name = components[first];
    if (!path.empty() && !source_archive_suffix(path.back()).empty())
    {
        name = archive_package_name(path.back());
        path.pop_back();
        if (!path.empty() && is_valid_upstream_version(path.back()))
            path.pop_back();
    }
    CustomSource source;
    source.type = CustomSourceType::SourceForge;
    source.project = components[first];
    source.path = join_components(path);
    return make_guess(std::move(source), name);
}

/// @brief Reads the source of an address on another host.
/// @param url Address without a fragment.
/// @param page Address without a query or fragment.
/// @param parts Host and path components of @p page.
/// @return A `git` source for a `.git` address, an `html` source for the directory of a
///         source archive, or an `html` source for the page.
/// @throws std::bad_alloc If memory runs out.
CustomSourceGuess other_host_guess(std::string_view url, std::string_view page,
                                   const UrlParts &parts)
{
    std::string_view trimmed = page;
    while (trimmed.ends_with('/'))
        trimmed.remove_suffix(1);
    const std::string last = parts.components.empty() ? std::string() : parts.components.back();
    CustomSource source;
    if (trimmed.ends_with(".git"))
    {
        source.type = CustomSourceType::Git;
        source.url = std::string(trimmed);
        return make_guess(std::move(source), last);
    }
    source.type = CustomSourceType::Html;
    if (!page.ends_with('/') && !source_archive_suffix(last).empty())
    {
        source.url = std::string(page.substr(0, page.rfind('/') + 1));
        return make_guess(std::move(source), archive_package_name(last));
    }
    source.url = std::string(url);
    return make_guess(std::move(source), last);
}
} // namespace

std::string_view custom_source_type_name(CustomSourceType type)
{
    switch (type)
    {
    case CustomSourceType::Git:
        return "git";
    case CustomSourceType::GitHub:
        return "github";
    case CustomSourceType::Html:
        return "html";
    case CustomSourceType::SourceForge:
        return "sourceforge";
    }
    return "git";
}

std::string default_archive_template(std::string_view git_url, bool commit)
{
    const UrlParts parts = split_http_url(git_url);
    if (parts.components.size() < 2 ||
        !std::ranges::all_of(parts.components, [](const std::string &component)
                             { return is_plain_component(component); }))
        return {};
    const std::string path = join_components(parts.components);
    const std::string_view ref = commit ? "{commit}" : "{tag}";
    if (parts.host == "github.com" && parts.components.size() == 2)
        return "https://github.com/" + path + "/archive/" +
               (commit ? std::string(ref) : "refs/tags/" + std::string(ref)) + ".tar.gz";
    if (parts.host == "gitlab.com" || parts.host.starts_with("gitlab."))
        return "https://" + parts.host + "/" + path + "/-/archive/" + std::string(ref) +
               "/{name}-" + std::string(ref) + ".tar.gz";
    if (parts.host == "codeberg.org" && parts.components.size() == 2)
        return "https://codeberg.org/" + path + "/archive/" + std::string(ref) + ".tar.gz";
    return {};
}

std::string repository_name(std::string_view url_or_repo)
{
    while (url_or_repo.ends_with('/'))
        url_or_repo.remove_suffix(1);
    if (url_or_repo.ends_with(".git"))
        url_or_repo.remove_suffix(4);
    const std::size_t slash = url_or_repo.find_last_of("/:");
    const std::string_view name =
        slash == std::string_view::npos ? url_or_repo : url_or_repo.substr(slash + 1);
    return std::string(name);
}

std::vector<std::string> custom_source_problems(const CustomSource &source,
                                                std::string_view pinned_version)
{
    std::vector<std::string> problems;
    if (source.type == CustomSourceType::Git)
        check_git_source(source, pinned_version, problems);
    else
        check_release_source(source, problems);
    for (const auto &[name, pattern] : {std::pair{"tag_pattern", &source.tag_pattern},
                                        std::pair{"file_pattern", &source.file_pattern}})
    {
        if (pattern->empty())
            continue;
        if (const std::string problem = version_pattern_problem(*pattern); !problem.empty())
            problems.push_back("'" + std::string(name) + "' cannot be used: " + problem);
    }
    if (!source.series.empty() && !is_valid_series(source.series))
        problems.push_back("'series' '" + source.series +
                           "' must be version numbers separated by dots, such as '2' or '2.30'");
    if (!pinned_version.empty() && !is_valid_upstream_version(pinned_version))
        problems.push_back("the pinned 'version' '" + std::string(pinned_version) +
                           "' is not a valid version");
    if (!pinned_version.empty() && !source.series.empty() &&
        !version_in_series(pinned_version, source.series))
        problems.push_back("the pinned 'version' '" + std::string(pinned_version) +
                           "' is not in the series '" + source.series + "'");
    return problems;
}

std::string custom_source_key(const CustomSource &source, std::string_view pinned_version)
{
    nlohmann::json key = nlohmann::json::object();
    key["type"] = custom_source_type_name(source.type);
    for (const auto &[name, value] :
         {std::pair{"url", &source.url}, std::pair{"repo", &source.repo},
          std::pair{"project", &source.project}, std::pair{"path", &source.path},
          std::pair{"branch", &source.branch}, std::pair{"tag_pattern", &source.tag_pattern},
          std::pair{"file_pattern", &source.file_pattern}, std::pair{"archive", &source.archive},
          std::pair{"series", &source.series}})
    {
        if (!value->empty())
            key[name] = *value;
    }
    if (source.prerelease)
        key["prerelease"] = true;
    if (!pinned_version.empty())
        key["version"] = std::string(pinned_version);
    // nlohmann::json keeps object keys sorted, so the text is canonical.
    return key.dump();
}

CustomSourceGuess custom_source_from_url(std::string_view address)
{
    const std::string https = https_address(address);
    const std::string_view url = std::string_view(https).substr(0, https.find('#'));
    const std::string_view page = url.substr(0, url.find('?'));
    // The port only matters to the address of another host, which is kept as written.
    const UrlParts parts = https.find_first_of(" \t\r\n") == std::string::npos
                               ? split_http_url(without_port(page))
                               : UrlParts{};
    if (parts.host.empty())
        throw std::runtime_error("'" + std::string(address) +
                                 "' is not the https:// or http:// address of a project (without "
                                 "a user name; git@github.com:<owner>/<name> works too)");
    if (parts.host == "github.com" || parts.host == "www.github.com")
        return github_guess(parts, address);
    if (parts.host == "gitlab.com" || parts.host.starts_with("gitlab.") ||
        parts.host == "codeberg.org")
        return git_host_guess(parts, address);
    if (parts.host == "sourceforge.net" || parts.host == "www.sourceforge.net" ||
        parts.host == "downloads.sourceforge.net")
        return sourceforge_guess(parts, address);
    return other_host_guess(url, page, parts);
}

std::string expand_archive_template(std::string_view url_template, std::string_view tag,
                                    std::string_view version, std::string_view commit,
                                    std::string_view name)
{
    std::string url;
    std::size_t index = 0;
    while (index < url_template.size())
    {
        bool replaced = false;
        for (const auto &[placeholder, value] : {std::pair{std::string_view("{tag}"), tag},
                                                 std::pair{std::string_view("{version}"), version},
                                                 std::pair{std::string_view("{commit}"), commit},
                                                 std::pair{std::string_view("{name}"), name}})
        {
            if (url_template.substr(index).starts_with(placeholder))
            {
                url += value;
                index += placeholder.size();
                replaced = true;
                break;
            }
        }
        if (!replaced)
            url += url_template[index++];
    }
    return url;
}

} // namespace alfs::core
