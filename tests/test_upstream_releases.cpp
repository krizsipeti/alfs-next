#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/SourceFiles.hpp"
#include "alfs/runner/UpstreamReleases.hpp"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestHttpServer.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::runner::UpstreamCandidate;
using alfs::test::require;

/// @brief Builds a tracked recipe.
/// @param id Package ID.
/// @param source Source settings.
/// @param version Pinned version, or empty.
/// @return The recipe.
/// @throws None.
alfs::core::CustomRecipe make_recipe(std::string id, alfs::core::CustomSource source,
                                     std::string version = {})
{
    alfs::core::CustomRecipe recipe;
    recipe.id = std::move(id);
    recipe.name = recipe.id;
    recipe.version = std::move(version);
    recipe.commands = {"true"};
    recipe.source = std::move(source);
    return recipe;
}

/// @brief Builds a `github` source.
/// @param repo `owner/name`.
/// @return The source.
/// @throws None.
alfs::core::CustomSource github_source(std::string repo)
{
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::GitHub;
    source.repo = std::move(repo);
    return source;
}

/// @brief Runs a function and returns the message of the exception it throws.
/// @param body Function expected to throw.
/// @return The message, or empty when nothing was thrown.
/// @throws None.
std::string error_of(const std::function<void()> &body)
{
    try
    {
        body();
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Its contents; empty when it cannot be read.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Writes a text file.
/// @param path File to write.
/// @param text Contents.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const fs::path &path, std::string_view text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    require(static_cast<bool>(output), "write " + path.string());
}

/// @brief A release list as GitHub's REST API answers it.
constexpr std::string_view kGitHubReleases = R"JSON([
  {"tag_name": "v2.5.0-rc1", "draft": false, "prerelease": true, "assets": []},
  {"tag_name": "v2.4.1", "draft": false, "prerelease": false, "assets": [
    {"name": "hello-2.4.1.tar.gz",
     "browser_download_url": "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1.tar.gz"},
    {"name": "hello-2.4.1.tar.xz",
     "browser_download_url": "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1.tar.xz",
     "digest": "sha256:6B86B273FF34FCE19D6B804EFF5A3F5747ADA4EAA22F1D49C01E52DDB7875B4B"},
    {"name": "hello-2.4.1.tar.xz.asc",
     "browser_download_url": "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1.tar.xz.asc"},
    {"name": "hello-2.4.1-win64.zip",
     "browser_download_url": "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1-win64.zip"},
    {"name": "broken.tar.gz", "browser_download_url": "javascript:alert(1)"
}]
},
  {"tag_name": "v3.0.0", "draft": true, "prerelease": false, "assets": []},
  {"tag_name": "nightly", "draft": false, "prerelease": false, "assets": []},
  {"tag_name": "v1.9.0", "draft": false, "prerelease": false, "assets": []}
])JSON";

/// @brief Checks the releases read from a GitHub API answer.
/// @throws std::runtime_error If a release or asset is misread.
void test_github_releases()
{
    const alfs::core::CustomRecipe recipe = make_recipe("hello", github_source("example/hello"));
    const alfs::runner::UpstreamEndpoints endpoints;
    const std::vector<UpstreamCandidate> candidates =
        alfs::runner::github_release_candidates(kGitHubReleases, recipe, endpoints);
    require(candidates.size() == 3, "drafts and tags without a version are left out");
    require(candidates.at(0).version == "2.5.0-rc1" && candidates.at(0).prerelease,
            "GitHub's pre-release mark is kept");
    const UpstreamCandidate &release = candidates.at(1);
    require(release.version == "2.4.1" && release.tag == "v2.4.1" && release.files.size() == 4,
            "assets with a usable URL are listed");
    require(release.files.at(1).checksum ==
                "sha256:6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b",
            "GitHub's digest is the upstream checksum, in lower case");
    require(release.files.at(0).checksum.empty(), "an asset without a digest has none");
    require(candidates.at(2).archive_url ==
                "https://github.com/example/hello/archive/refs/tags/v1.9.0.tar.gz",
            "every release has its tag archive");

    const alfs::runner::UpstreamChoice newest =
        alfs::runner::select_upstream_release(recipe, candidates);
    require(newest.candidate.version == "2.4.1" && newest.file.name == "hello-2.4.1.tar.xz" &&
                !newest.file.checksum.empty(),
            "the newest release, its .tar.xz asset before the .tar.gz one");

    alfs::core::CustomSource with_prereleases = github_source("example/hello");
    with_prereleases.prerelease = true;
    const alfs::runner::UpstreamChoice candidate =
        alfs::runner::select_upstream_release(make_recipe("hello", with_prereleases), candidates);
    require(candidate.candidate.version == "2.5.0-rc1" &&
                candidate.file.name == "hello-2.5.0-rc1.tar.gz" &&
                candidate.file.url ==
                    "https://github.com/example/hello/archive/refs/tags/v2.5.0-rc1.tar.gz",
            "a release without assets gives its tag archive, named after the package");

    const alfs::runner::UpstreamChoice pinned = alfs::runner::select_upstream_release(
        make_recipe("hello", github_source("example/hello"), "1.9.0"), candidates);
    require(pinned.candidate.version == "1.9.0", "a pinned version is taken as it is");
    alfs::core::CustomSource series = github_source("example/hello");
    series.series = "1";
    require(alfs::runner::select_upstream_release(make_recipe("hello", series), candidates)
                    .candidate.version == "1.9.0",
            "a series keeps the newest release in it");
}

/// @brief Checks the messages of GitHub API errors.
/// @throws std::runtime_error If an error answer is accepted.
void test_github_errors()
{
    const alfs::core::CustomRecipe recipe = make_recipe("hello", github_source("example/hello"));
    const alfs::runner::UpstreamEndpoints endpoints;
    const std::string limited = error_of(
        [&]
        {
            static_cast<void>(alfs::runner::github_release_candidates(
                R"({"message": "API rate limit exceeded"})", recipe, endpoints));
        });
    require(limited.find("API rate limit exceeded") != std::string::npos, "GitHub's message");
    const std::string garbage = error_of(
        [&]
        {
            static_cast<void>(alfs::runner::github_release_candidates("<html>", recipe, endpoints));
        });
    require(garbage.find("is not JSON") != std::string::npos, "an answer that is no JSON");
}

/// @brief Checks the link extraction and resolution of download pages.
/// @throws std::runtime_error If a link is misread or misresolved.
void test_html_links()
{
    const std::vector<std::string> links = alfs::runner::html_links(
        R"(<a href="a.tgz">a</a> <A HREF='b.tgz'>b</A> <a href=c.tgz>c</a>
<a data-href="no.tgz"> <a href = "d.tgz?x=1&amp;y=2"> <link rel=x href=/style.css>)");
    require(links == std::vector<std::string>(
                         {"a.tgz", "b.tgz", "c.tgz", "d.tgz?x=1&y=2", "/style.css"}),
            "quoted, unquoted, and spaced links; no data-href");
    const std::string page = "https://h.example/dir/index.html";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"file.tar.gz", "https://h.example/dir/file.tar.gz"},
        {"../up/file.tgz", "https://h.example/up/file.tgz"},
        {"./a/../b.tgz", "https://h.example/dir/b.tgz"},
        {"/abs/file.tgz", "https://h.example/abs/file.tgz"},
        {"//cdn.example/x.tgz", "https://cdn.example/x.tgz"},
        {"ftp://ftp.example/x.tgz", "ftp://ftp.example/x.tgz"},
        {"file.tgz#part", "https://h.example/dir/file.tgz"},
        {"file.tgz?raw=1", "https://h.example/dir/file.tgz?raw=1"},
        {"mailto:someone@example.org", ""},
        {"javascript:void(0)", ""},
        {"data:text/plain,x", ""},
        {"file:///etc/passwd", ""},
        {"#top", ""}};
    for (const auto &[link, expected] : cases)
        require(alfs::runner::resolve_link(page, link) == expected, "resolve " + link);
    require(alfs::runner::resolve_link("https://h.example", "x.tgz") == "https://h.example/x.tgz",
            "a page without a path");
}

/// @brief Checks the releases read from a download page.
/// @throws std::runtime_error If a file is misread or the wrong one is picked.
void test_html_candidates()
{
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::Html;
    source.url = "https://thekelleys.org.uk/dnsmasq/";
    const alfs::core::CustomRecipe recipe = make_recipe("dnsmasq", source);
    const std::vector<UpstreamCandidate> candidates = alfs::runner::html_file_candidates(
        R"(<a href="?C=M;O=A">Last modified</a> <a href="../">Parent</a>
<a href="dnsmasq-2.89.tar.gz">x</a> <a href="dnsmasq-2.90.tar.gz">x</a>
<a href="dnsmasq-2.90.tar.xz">x</a> <a href="dnsmasq-2.90.tar.xz.asc">x</a>
<a href="dnsmasq-2.91rc1.tar.xz">x</a> <a href="https://mirror.example.org/dnsmasq-2.88.tar.gz">x</a>
<a href="dnsmasq 2.87.tar.gz">x</a> <a href="CHANGELOG">x</a>)",
        source.url, recipe);
    require(candidates.size() == 4, "four versions with files");
    require(candidates.at(1).version == "2.90" && candidates.at(1).files.size() == 2 &&
                candidates.at(1).files.at(0).url ==
                    "https://thekelleys.org.uk/dnsmasq/dnsmasq-2.90.tar.gz",
            "the files of one version are collected, their links resolved");
    require(candidates.at(3).files.at(0).url == "https://mirror.example.org/dnsmasq-2.88.tar.gz",
            "an absolute link stays");
    const alfs::runner::UpstreamChoice choice =
        alfs::runner::select_upstream_release(recipe, candidates);
    require(choice.candidate.version == "2.90" && choice.file.name == "dnsmasq-2.90.tar.xz",
            "the newest release (no release candidate), as .tar.xz");
}

/// @brief A SourceForge project feed.
constexpr std::string_view kSourceForgeFeed = R"(<?xml version="1.0" encoding="utf-8"?>
<rss xmlns:media="http://video.search.yahoo.com/mrss/" version="2.0"><channel>
<title>MiniDLNA</title>
<item><title><![CDATA[/minidlna/1.3.3/minidlna-1.3.3.tar.gz]]></title>
<media:content url="https://sourceforge.net/x" filesize="1"><media:hash algo="md5">0123456789ABCDEF0123456789abcdef</media:hash></media:content></item>
<item><title><![CDATA[/minidlna/1.3.3/]]></title></item>
<item><title><![CDATA[/minidlna/1.3.2/minidlna-1.3.2.tar.gz]]></title>
<media:content><media:hash algo="md5">not-a-digest</media:hash></media:content></item>
<item><title><![CDATA[/other/minidlna-9.0.tar.gz]]></title></item>
<item><title><![CDATA[/minidlna/../minidlna-9.1.tar.gz]]></title></item>
</channel></rss>)";

/// @brief Checks the releases read from a SourceForge project feed.
/// @throws std::runtime_error If a file is misread.
void test_sourceforge_feed()
{
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::SourceForge;
    source.project = "minidlna";
    source.path = "minidlna/";
    const alfs::core::CustomRecipe recipe = make_recipe("minidlna", source);
    const alfs::runner::UpstreamEndpoints endpoints;
    const std::vector<UpstreamCandidate> candidates =
        alfs::runner::sourceforge_file_candidates(kSourceForgeFeed, recipe, endpoints);
    require(candidates.size() == 2, "files of the folder only, no folders, no '..'");
    const alfs::runner::UpstreamFile &file = candidates.at(0).files.at(0);
    require(file.url == "https://downloads.sourceforge.net/project/minidlna/minidlna/1.3.3/"
                        "minidlna-1.3.3.tar.gz",
            "files download through the redirector");
    require(file.checksum == "md5:0123456789abcdef0123456789abcdef", "the feed's MD5");
    require(candidates.at(1).files.at(0).checksum.empty(), "an invalid digest is dropped");
    require(!error_of(
                 [&]
                 {
                     static_cast<void>(
                         alfs::runner::sourceforge_file_candidates("<rss", recipe, endpoints));
                 })
                 .empty(),
            "a broken feed is an error");
}

/// @brief Checks the requests list_upstream_candidates() makes.
/// @throws std::runtime_error If a request goes to the wrong address.
void test_upstream_requests()
{
    std::vector<std::string> requested;
    alfs::runner::UpstreamAccess access;
    access.endpoints.github_api = "http://127.0.0.1:1/api";
    access.endpoints.sourceforge = "http://127.0.0.1:1/sf";
    access.fetch_text = [&requested](const std::string &url)
    {
        requested.push_back(url);
        return url.find("/api/") != std::string::npos ? std::string("[]")
                                                      : std::string(kSourceForgeFeed);
    };
    static_cast<void>(alfs::runner::list_upstream_candidates(
        make_recipe("hello", github_source("example/hello")), access));
    alfs::core::CustomSource sourceforge;
    sourceforge.type = alfs::core::CustomSourceType::SourceForge;
    sourceforge.project = "minidlna";
    sourceforge.path = "minidlna files";
    static_cast<void>(
        alfs::runner::list_upstream_candidates(make_recipe("minidlna", sourceforge), access));
    require(
        requested ==
            std::vector<std::string>(
                {"http://127.0.0.1:1/api/repos/example/hello/releases?per_page=100",
                 "http://127.0.0.1:1/sf/projects/minidlna/rss?path=/minidlna%20files&limit=500"}),
        "the GitHub API and the encoded SourceForge feed");
}

/// @brief Checks the candidates of a Git repository's tags and branch.
/// @throws std::runtime_error If a ref is misread.
void test_git_candidates()
{
    const std::string head = "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678";
    const std::string tagged = "0123456789abcdef0123456789abcdef01234567";
    const std::vector<alfs::runner::FirmwareRef> refs = {
        {"main", head, false},         {"v2.0.10", tagged, true},
        {"v2.0.9", tagged, true},      {"RC_1_2", tagged, true},
        {"bad;tag-1.0", tagged, true}, {"libtorrent-1_2_19", tagged, true}};
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::Git;
    source.url = "https://github.com/arvidn/libtorrent.git";
    const alfs::core::CustomRecipe tags = make_recipe("torrent", source);
    const std::vector<UpstreamCandidate> candidates = alfs::runner::git_tag_candidates(refs, tags);
    require(candidates.size() == 3, "tags with a version only");
    require(candidates.at(0).archive_url ==
                    "https://github.com/arvidn/libtorrent/archive/refs/tags/v2.0.10.tar.gz" &&
                candidates.at(0).commit == tagged,
            "a tag's archive and commit");
    require(candidates.at(2).version == "1.2.19", "the repository name and underscores");
    const alfs::runner::UpstreamChoice choice =
        alfs::runner::select_upstream_release(tags, candidates);
    require(choice.candidate.version == "2.0.10" && choice.file.name == "torrent-2.0.10.tar.gz",
            "2.0.10 is newer than 2.0.9; the archive is named after the package");

    source.branch = "main";
    const alfs::core::CustomRecipe branch = make_recipe("torrent", source);
    const std::vector<UpstreamCandidate> heads = alfs::runner::git_tag_candidates(refs, branch);
    require(heads.size() == 1 && heads.front().version == "git.a1b2c3d4e5f6" &&
                heads.front().archive_url ==
                    "https://github.com/arvidn/libtorrent/archive/" + head + ".tar.gz",
            "a branch head is one candidate with its commit archive");
    require(alfs::runner::select_upstream_release(branch, heads).file.name ==
                "torrent-git.a1b2c3d4e5f6.tar.gz",
            "a branch head is never left out as a pre-release");
    source.branch = "dev";
    const std::string missing = error_of(
        [&]
        { static_cast<void>(alfs::runner::git_tag_candidates(refs, make_recipe("t", source))); });
    require(missing.find("Branch 'dev' is not in") != std::string::npos, "a missing branch");
}

/// @brief Checks the message when no release fits.
/// @throws std::runtime_error If the message does not say why.
void test_nothing_fits()
{
    const alfs::core::CustomRecipe recipe = make_recipe("hello", github_source("example/hello"));
    UpstreamCandidate rc;
    rc.version = "2.0rc1";
    rc.archive_url = "https://example.org/a.tar.gz";
    const std::string prereleases =
        error_of([&] { static_cast<void>(alfs::runner::select_upstream_release(recipe, {rc})); });
    require(prereleases.find("1 pre-releases left out (prerelease = true accepts them)") !=
                std::string::npos,
            "the pre-releases are counted: " + prereleases);
    const std::string none =
        error_of([&] { static_cast<void>(alfs::runner::select_upstream_release(recipe, {})); });
    require(none.find("no tag gives a version (set tag_pattern)") != std::string::npos,
            "no version at all: " + none);
}

/// @brief Runs `git` with a test-only identity and no user or system configuration.
/// @param directory Working directory.
/// @param arguments Arguments after `git`.
/// @throws std::runtime_error If git fails.
void run_git(const fs::path &directory, const std::vector<std::string> &arguments)
{
    alfs::core::SubprocessRequest request;
    request.argv = {"git",
                    "-c",
                    "user.name=alfs-test",
                    "-c",
                    "user.email=alfs-test@example.invalid",
                    "-c",
                    "commit.gpgsign=false",
                    "-c",
                    "tag.gpgsign=false"};
    request.argv.insert(request.argv.end(), arguments.begin(), arguments.end());
    request.environment = {"GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null", "LC_ALL=C"};
    request.working_directory = directory;
    const alfs::core::SubprocessResult result = alfs::core::run_subprocess(request);
    require(result.exit_code == 0, "git " + arguments.front() + ": " + result.output);
}

/// @brief Checks list_git_refs() against a local repository.
/// @throws std::runtime_error If a ref is missing or an option-like URL is accepted.
void test_list_git_refs()
{
    alfs::core::SubprocessRequest probe;
    probe.argv = {"git", "--version"};
    if (alfs::core::run_subprocess(probe).exit_code != 0)
    {
        alfs::test::skip_check("git is not installed");
        return;
    }
    const alfs::test::TempDir dir("alfs-upstream-git");
    const fs::path repo = dir.path() / "repo";
    fs::create_directories(repo);
    run_git(repo, {"init", "-q", "-b", "main"});
    run_git(repo, {"commit", "-q", "--allow-empty", "-m", "one"});
    run_git(repo, {"tag", "v1.0"});
    run_git(repo, {"commit", "-q", "--allow-empty", "-m", "two"});
    run_git(repo, {"tag", "-a", "v1.1", "-m", "release 1.1"});
    const std::vector<alfs::runner::FirmwareRef> refs = alfs::runner::list_git_refs(repo.string());
    const auto find = [&refs](std::string_view name, bool tag)
    {
        return std::ranges::find_if(refs, [&](const alfs::runner::FirmwareRef &ref)
                                    { return ref.name == name && ref.tag == tag; });
    };
    require(find("main", false) != refs.end(), "the branch is listed");
    require(find("v1.0", true) != refs.end() && find("v1.1", true) != refs.end(),
            "both tags are listed");
    require(find("v1.1", true)->commit == find("main", false)->commit,
            "an annotated tag gives its commit, not the tag object");
    const fs::path marker = dir.path() / "marker";
    const std::string option = error_of(
        [&]
        {
            static_cast<void>(
                alfs::runner::list_git_refs("--upload-pack=touch " + marker.string()));
        });
    require(option.find("Unable to list the tags of") != std::string::npos && !fs::exists(marker),
            "an option-like URL is a path, not an option");
}

/// @brief Body of a test archive: a gzip signature and some bytes.
const std::string kArchiveBody = std::string("\x1f\x8b\x08\x00", 4) + "alfs-next test archive";

/// @brief Makes the recipe of the download cases: dnsmasq from a download page.
/// @return The recipe.
/// @throws None.
alfs::core::CustomRecipe download_recipe()
{
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::Html;
    source.url = "https://example.org/dnsmasq/";
    return make_recipe("dnsmasq", source);
}

/// @brief Fetch options of the download cases: one attempt, no waiting.
/// @return The options.
/// @throws None.
alfs::runner::SourceFetchOptions quick_fetch_options()
{
    alfs::runner::SourceFetchOptions options;
    options.retries = 0;
    options.round_wait = 0;
    options.connect_timeout = 5;
    return options;
}

/// @brief Checks the Authorization header the GitHub API requests carry.
/// @throws std::runtime_error If a header is built for the wrong URL or token.
void test_github_token()
{
    const std::string api = "https://api.github.com/repos/example/hello/releases?per_page=100";
    unsetenv("GITHUB_TOKEN"); // NOLINT(concurrency-mt-unsafe)
    unsetenv("GH_TOKEN");     // NOLINT(concurrency-mt-unsafe)
    require(alfs::runner::github_authorization(api).empty(), "no token, no header");
    setenv("GITHUB_TOKEN", "tok1", 1); // NOLINT(concurrency-mt-unsafe)
    require(alfs::runner::github_authorization(api) == "Authorization: Bearer tok1",
            "the token is the bearer of the API request");
    require(alfs::runner::github_authorization("https://example.org/x.tar.gz").empty(),
            "another host stays anonymous");
    require(alfs::runner::github_authorization(
                "https://github.com/example/hello/releases/download/v1/hello.tar.gz")
                .empty(),
            "the downloads stay anonymous");
    require(alfs::runner::github_authorization("https://api.github.com.evil.test/x").empty(),
            "another API host stays anonymous");
    // A custom API base authenticates its own URLs and nothing else.
    const std::string enterprise = "https://github.example.com/api/v3";
    require(alfs::runner::github_authorization("https://github.example.com/api/v3/repos/x/releases",
                                               enterprise) == "Authorization: Bearer tok1",
            "a custom API base gets the token");
    // The arguments are correct: `api` is the URL, `enterprise` the API base.
    // NOLINTNEXTLINE(readability-suspicious-call-argument)
    require(alfs::runner::github_authorization(api, enterprise).empty(),
            "the public API is outside a custom base");
    require(
        alfs::runner::github_authorization("https://github.example.com/api/v3repos/x", enterprise)
            .empty(),
        "a base without the slash is not a prefix");
    require(alfs::runner::github_authorization("https://github.example.com/api/v3/repos/x",
                                               "https://github.example.com/api/v3/") ==
                "Authorization: Bearer tok1",
            "a trailing slash in the base is ignored");
    require(alfs::runner::github_authorization("http://github.example.com/api/v3/repos/x/releases",
                                               "http://github.example.com/api/v3")
                .empty(),
            "a token is never sent in cleartext to a remote http API base");
    require(alfs::runner::github_authorization("http://127.0.0.1:9999/api/repos/x/releases",
                                               "http://127.0.0.1:9999/api") ==
                "Authorization: Bearer tok1",
            "a loopback http API base (the tests) still gets the token");
    setenv("GITHUB_TOKEN", "bad token", 1); // NOLINT(concurrency-mt-unsafe)
    require(alfs::runner::github_authorization(api).empty(),
            "a token with a space is none, it would break the header");
    setenv("GITHUB_TOKEN", "", 1); // NOLINT(concurrency-mt-unsafe)
    require(alfs::runner::github_authorization(api).empty(), "an empty token is none");
    unsetenv("GITHUB_TOKEN");      // NOLINT(concurrency-mt-unsafe)
    setenv("GH_TOKEN", "tok2", 1); // NOLINT(concurrency-mt-unsafe)
    require(alfs::runner::github_authorization(api) == "Authorization: Bearer tok2",
            "GH_TOKEN works too");
    unsetenv("GH_TOKEN"); // NOLINT(concurrency-mt-unsafe)
}

/// @brief Checks the download of a picked release and its record.
/// @throws std::runtime_error If the release is misrecorded.
void test_download_release()
{
    const alfs::test::TempDir dir("alfs-upstream-download");
    const fs::path expected_file = dir.path() / "expected";
    write_text(expected_file, kArchiveBody);
    const std::string md5 = alfs::runner::file_digest(expected_file, "md5");
    const alfs::core::CustomRecipe recipe = download_recipe();
    alfs::test::ScriptedHttpServer server(
        {{.status = "200 OK", .headers = {}, .body = kArchiveBody}});
    alfs::runner::UpstreamChoice choice;
    choice.candidate.version = "2.90";
    choice.file = {.name = "dnsmasq-2.90.tar.gz",
                   .url = server.url("/dnsmasq-2.90.tar.gz"),
                   .checksum = "md5:" + md5};
    const fs::path cache = dir.path() / "cache";
    const alfs::core::CustomRelease release =
        alfs::runner::download_custom_release(recipe, choice, quick_fetch_options(), {}, cache);
    server.join_and_rethrow();
    require(release.sha256 == alfs::runner::file_digest(expected_file, "sha256") &&
                release.size == kArchiveBody.size(),
            "the SHA-256 and size of the downloaded file");
    require(release.version == "2.90" && release.filename == "dnsmasq-2.90.tar.gz" &&
                release.url == choice.file.url && release.upstream_checksum == "md5:" + md5,
            "the release fields");
    require(release.source_key == alfs::core::custom_source_key(*recipe.source, "") &&
                release.resolved_at.size() == 20 && release.resolved_at.ends_with('Z'),
            "the source key and a UTC time");
    require(read_text(cache / "dnsmasq-2.90.tar.gz") == kArchiveBody,
            "the file is kept in the source cache");
}

/// @brief Checks that a file failing its upstream checksum and an unsafe file name are refused.
/// @throws std::runtime_error If a bad file or name is accepted.
void test_download_refusals()
{
    const alfs::core::CustomRecipe recipe = download_recipe();
    const alfs::runner::SourceFetchOptions options = quick_fetch_options();
    {
        alfs::test::ScriptedHttpServer server(
            {{.status = "200 OK", .headers = {}, .body = kArchiveBody}});
        alfs::runner::UpstreamChoice choice;
        choice.candidate.version = "2.90";
        choice.file = {.name = "dnsmasq-2.90.tar.gz",
                       .url = server.url("/dnsmasq-2.90.tar.gz"),
                       .checksum = "md5:00000000000000000000000000000000"};
        const std::string message = error_of(
            [&]
            {
                static_cast<void>(
                    alfs::runner::download_custom_release(recipe, choice, options, {}, {}));
            });
        server.join_and_rethrow();
        require(message.find("Unable to download dnsmasq-2.90.tar.gz") != std::string::npos,
                "a file that fails the upstream checksum: " + message);
    }
    alfs::runner::UpstreamChoice unsafe;
    unsafe.candidate.version = "1.0";
    unsafe.file = {.name = "../evil.tar.gz", .url = "https://example.org/x", .checksum = {}};
    require(error_of(
                [&]
                {
                    static_cast<void>(
                        alfs::runner::download_custom_release(recipe, unsafe, options, {}, {}));
                }).find("cannot name a file") != std::string::npos,
            "an unsafe file name is refused before any download");
}

/// @brief Runs alfs-builder in a directory.
/// @param directory Working directory.
/// @param arguments Arguments after the program name.
/// @return Exit code and the combined output.
/// @throws None.
alfs::core::SubprocessResult run_builder(const fs::path &directory,
                                         const std::vector<std::string> &arguments)
{
    alfs::core::SubprocessRequest request;
    request.argv = {ALFS_BUILDER_PATH};
    request.argv.insert(request.argv.end(), arguments.begin(), arguments.end());
    request.working_directory = directory;
    return alfs::core::run_subprocess(request);
}

/// @brief Checks `alfs-builder custom-update` end to end against a download page.
/// @throws std::runtime_error If the command fails or records the wrong release.
void test_custom_update_command()
{
    const alfs::test::TempDir dir("alfs-custom-update");
    const std::string page = R"(<a href="dnsmasq-2.89.tar.gz">old</a>
<a href="dnsmasq-2.90.tar.gz">new</a> <a href="dnsmasq-2.91rc1.tar.gz">rc</a>)";
    alfs::test::ScriptedHttpServer server(
        {{.status = "200 OK", .headers = {}, .body = page},
         {.status = "200 OK", .headers = {}, .body = kArchiveBody},
         {.status = "200 OK", .headers = {}, .body = page}});
    write_text(dir.path() / "custom.toml",
               "[[package]]\nid = \"dnsmasq\"\ncommands = [\"make install\"]\n"
               "source = { type = \"html\", url = \"" +
                   server.url("/dnsmasq/") +
                   "\" }\n\n[[package]]\nid = \"untracked\"\ncommands = [\"true\"]\n");
    const alfs::core::SubprocessResult update = run_builder(
        dir.path(), {"--events", "events.jsonl", "custom-update", "--file", "custom.toml"});
    require(update.exit_code == 0, "custom-update succeeds: " + update.output);
    require(update.output.find("[CUSTOM] dnsmasq: locked 2.90, SHA-256 ") != std::string::npos &&
                update.output.find("(upstream") == std::string::npos,
            "the release is locked with a computed checksum: " + update.output);
    const alfs::core::CustomLock lock = alfs::core::read_custom_lock(dir.path() / "custom.lock");
    require(lock.size() == 1 && lock.at("dnsmasq").version == "2.90" &&
                lock.at("dnsmasq").url == server.url("/dnsmasq/dnsmasq-2.90.tar.gz"),
            "the lock records the release");
    const std::string events = read_text(dir.path() / "events.jsonl");
    require(events.find(R"("id":"custom/dnsmasq")") != std::string::npos &&
                events.find(R"("event":"summary")") != std::string::npos,
            "a step per package and a summary: " + events);

    const alfs::core::SubprocessResult check =
        run_builder(dir.path(), {"custom-update", "--check", "--file", "custom.toml"});
    server.join_and_rethrow();
    require(check.exit_code == 0 &&
                check.output.find("[CHECK] dnsmasq: up to date (2.90)") != std::string::npos,
            "--check finds the lock current: " + check.output);

    const alfs::core::SubprocessResult unknown =
        run_builder(dir.path(), {"custom-update", "--file", "custom.toml", "nosuch"});
    require(unknown.exit_code != 0 &&
                unknown.output.find("'nosuch' is not a package of") != std::string::npos,
            "an unknown ID is an error: " + unknown.output);
    const alfs::core::SubprocessResult untracked =
        run_builder(dir.path(), {"custom-update", "--file", "custom.toml", "untracked"});
    require(untracked.exit_code != 0 &&
                untracked.output.find("has no [package.source]") != std::string::npos,
            "an untracked ID is an error: " + untracked.output);
}
} // namespace

/// @brief Runs the upstream release tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("github_releases", test_github_releases);
    cases.run("github_errors", test_github_errors);
    cases.run("html_links", test_html_links);
    cases.run("html_candidates", test_html_candidates);
    cases.run("sourceforge_feed", test_sourceforge_feed);
    cases.run("upstream_requests", test_upstream_requests);
    cases.run("github_token", test_github_token);
    cases.run("git_candidates", test_git_candidates);
    cases.run("nothing_fits", test_nothing_fits);
    cases.run("list_git_refs", test_list_git_refs);
    cases.run("download_release", test_download_release);
    cases.run("download_refusals", test_download_refusals);
    cases.run("custom_update_command", test_custom_update_command);
    return cases.finish();
}
