/// @file test_http_download.cpp
/// @brief http_download() and its helpers on local files and a loopback server, without network.

#include "alfs/runner/HttpDownload.hpp"

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <iterator>
#include <stdexcept>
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

using alfs::runner::DownloadRetry;
using alfs::runner::http_content_length;
using alfs::runner::http_download;
using alfs::runner::HttpDownloadOptions;
using alfs::runner::HttpDownloadResult;
using alfs::runner::is_downloadable_url;
using alfs::test::require;
using alfs::test::ScriptedHttpServer;

/// @brief Writes a file, replacing what it held.
/// @param path File to write.
/// @param content Bytes to store.
/// @return @p path.
/// @throws std::runtime_error If the file cannot be written.
fs::path write_file(const fs::path &path, std::string_view content)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    if (!output)
        throw std::runtime_error("Unable to write " + path.string());
    return path;
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Its bytes; empty when it cannot be read.
/// @throws None.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Gives the `file://` URL of a local file.
/// @param path Absolute path.
/// @return `file://` followed by @p path.
/// @throws None.
std::string file_url(const fs::path &path)
{
    return "file://" + path.string();
}

/// @brief Download options for local fixtures: `file://` allowed and no retries.
/// @return The options.
/// @throws None.
HttpDownloadOptions local_options()
{
    HttpDownloadOptions options;
    options.allow_file_url = true;
    options.retries = 0;
    return options;
}

/// @brief Records retry notices and asks to stop once the first one arrived.
///
/// @details The stop request ends the wait before the retry at once, so a test
/// sees the notice without sleeping through the back-off.
struct RetryRecorder
{
    std::vector<DownloadRetry> notices;

    /// @brief Installs the recorder's hooks into download options.
    /// @param options Options to extend; they refer to this recorder afterwards.
    /// @throws None.
    void attach(HttpDownloadOptions &options)
    {
        options.on_retry = [this](const DownloadRetry &retry)
        {
            notices.push_back(retry);
        };
        options.should_stop = [this]
        {
            return !notices.empty();
        };
    }
};

/// @brief Downloads from a scripted server until the first retry notice, then stops.
/// @param server Server that answers the requests of the first attempt.
/// @param path URL path to request.
/// @param destination File receiving the body.
/// @param[out] result Outcome of the stopped download.
/// @return The retry notice.
/// @throws std::runtime_error If no retry was announced or the server failed.
DownloadRetry first_retry(ScriptedHttpServer &server, std::string_view path,
                          const fs::path &destination, HttpDownloadResult &result)
{
    RetryRecorder recorder;
    HttpDownloadOptions options;
    options.retries = 2;
    recorder.attach(options);
    result = http_download(server.url(path), destination, options);
    server.join_and_rethrow();
    require(recorder.notices.size() == 1, "the failed attempt is announced as a retry");
    return recorder.notices.front();
}

/// @brief Checks which URL schemes count as downloadable.
/// @throws std::runtime_error If a check fails.
void test_downloadable_schemes()
{
    require(is_downloadable_url("http://example.org/a.tar.xz") &&
                is_downloadable_url("https://example.org/a.tar.xz") &&
                is_downloadable_url("ftp://example.org/a.tar.xz"),
            "http, https, and ftp URLs are downloadable");
    require(is_downloadable_url("HTTPS://example.org/a.tar.xz") &&
                is_downloadable_url("Ftp://example.org/a.tar.xz"),
            "the scheme is compared without regard to case");
    require(!is_downloadable_url("file:///srv/a.tar.xz") &&
                is_downloadable_url("file:///srv/a.tar.xz", true) &&
                is_downloadable_url("FILE:///srv/a.tar.xz", true),
            "a file:// URL is downloadable only when allowed");
    require(!is_downloadable_url("") && !is_downloadable_url("http:/example.org/a") &&
                !is_downloadable_url(" http://example.org/a") &&
                !is_downloadable_url("ftps://example.org/a") &&
                !is_downloadable_url("sftp://example.org/a") &&
                !is_downloadable_url("example.org/a.tar.xz") &&
                !is_downloadable_url("/sources/a.tar.xz", true),
            "other schemes, bare paths, and malformed URLs are not downloadable");
}

/// @brief Refuses a URL whose scheme is not allowed, before any transfer.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_refused_url(const fs::path &root)
{
    const fs::path source = write_file(root / "refused-source.txt", "local file\n");
    const fs::path destination = root / "refused.txt";
    const std::string url = file_url(source);
    const HttpDownloadResult result = http_download(url, destination);
    require(!result.ok && result.error == "not an http://, https://, or ftp:// URL",
            "a file:// URL is refused unless the options allow it");
    require(result.served_url == url && result.http_code == 0 && result.size == 0 &&
                !result.stopped,
            "a refused URL reports no transfer");
    require(!fs::exists(destination), "a refused URL creates no destination");
    require(http_content_length(url) == -1 && http_content_length("sources/a.tar.xz") == -1,
            "the size of a file:// URL or a bare path is never asked for");
}

/// @brief Downloads a local file into a destination that held older, longer content.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_local_download(const fs::path &root)
{
    std::string body(20000, '\0');
    for (std::size_t index = 0; index < body.size(); ++index)
        body[index] = static_cast<char>(index % 251);
    const fs::path source = write_file(root / "local-source.bin", body);
    const fs::path destination = write_file(root / "local.bin", std::string(30000, 'x'));
    const std::string url = file_url(source);
    const HttpDownloadResult result = http_download(url, destination, local_options());
    require(result.ok && result.error.empty() && !result.stopped,
            "a local file:// download succeeds when the options allow it");
    require(result.size == body.size() && read_file(destination) == body,
            "the destination holds exactly the downloaded bytes");
    require(result.served_url == url, "the result names the URL that served the file");
}

/// @brief Fails on a missing local file without a retry and removes the old destination.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_missing_local_file(const fs::path &root)
{
    const fs::path destination = write_file(root / "missing.bin", "stale\n");
    int retries = 0;
    HttpDownloadOptions options = local_options();
    options.retries = 2;
    options.on_retry = [&retries](const DownloadRetry & /*retry*/)
    {
        ++retries;
    };
    const HttpDownloadResult result =
        http_download(file_url(root / "no-such-file.tar.xz"), destination, options);
    require(!result.ok && !result.error.empty() && !result.stopped,
            "a missing local file fails with the transfer error");
    require(retries == 0, "a file that cannot be read is not retried");
    require(!fs::exists(destination), "a failed download removes the destination");
}

/// @brief Throws when the destination cannot be created.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_unwritable_destination(const fs::path &root)
{
    const fs::path source = write_file(root / "unwritable-source.txt", "content\n");
    std::string message;
    try
    {
        static_cast<void>(http_download(file_url(source), root / "no-such-directory" / "file.txt",
                                        local_options()));
    }
    catch (const std::runtime_error &error)
    {
        message = error.what();
    }
    require(message.starts_with("Unable to write "), "a destination that cannot be created throws");
}

/// @brief Rejects an empty body, and stops when asked during the wait before a retry.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_empty_download(const fs::path &root)
{
    const fs::path source = write_file(root / "empty-source.txt", "");
    const fs::path destination = root / "empty.txt";
    const std::string url = file_url(source);
    const HttpDownloadResult result = http_download(url, destination, local_options());
    require(!result.ok && result.http_code == 0 &&
                result.error == "the download was empty (0 bytes)",
            "an empty local file fails the download");
    require(!fs::exists(destination), "an empty download leaves no destination");

    RetryRecorder recorder;
    HttpDownloadOptions options = local_options();
    options.retries = 2;
    recorder.attach(options);
    const HttpDownloadResult stopped = http_download(url, destination, options);
    require(recorder.notices.size() == 1,
            "an empty body is retried, and the stop request ends the wait");
    const DownloadRetry &retry = recorder.notices.front();
    require(retry.attempt == 1 && retry.max_attempts == 3 && retry.delay_seconds == 2,
            "the first retry of three attempts waits two seconds");
    require(retry.reason == "the download was empty (0 bytes)" && retry.served_url == url &&
                !retry.redirected,
            "the retry notice says why the attempt failed");
    require(retry.user_agent_profile == "browser",
            "the next attempt uses the next User-Agent in turn, a browser one");
    require(!stopped.ok && stopped.stopped && stopped.error == "stopped by request",
            "a stop request during the wait ends the download");
    require(!fs::exists(destination), "a stopped download leaves no destination");
}

/// @brief Checks a body against its file name when the options name the file.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_content_check(const fs::path &root)
{
    const fs::path page =
        write_file(root / "challenge.html",
                   "<!DOCTYPE html>\n<html><body>Checking your browser</body></html>\n");
    const fs::path text = write_file(root / "not-found.txt", "Not Found\n");
    const fs::path gzip =
        write_file(root / "gzip.bin", std::string("\x1F\x8B\x08\x00", 4) + "rest");
    const fs::path destination = root / "content.out";
    const auto fetch = [&destination](const fs::path &source, const std::string &content_name)
    {
        HttpDownloadOptions options = local_options();
        options.content_name = content_name;
        return http_download(file_url(source), destination, options);
    };

    require(fetch(gzip, "pkg-1.0.tar.gz").ok,
            "a body with an archive signature fits an archive name");
    const HttpDownloadResult not_archive = fetch(text, "pkg-1.0.tar.xz");
    require(!not_archive.ok && not_archive.http_code == 0 &&
                not_archive.error.starts_with("the download is not an archive"),
            "a body without an archive signature fails an archive download");
    const HttpDownloadResult html = fetch(page, "fix-1.patch");
    require(!html.ok && html.http_code == 403 &&
                html.error == "server sent an HTML page instead of the file",
            "an HTML page instead of a patch counts as HTTP 403");
    require(!fs::exists(destination), "a rejected body leaves no destination");
    require(fetch(page, "manual.html").ok, "an HTML page is accepted for an .html name");
    require(fetch(text, "").ok, "without a file name any non-empty body is accepted");

    RetryRecorder recorder;
    HttpDownloadOptions options = local_options();
    options.retries = 1;
    options.content_name = "fix-1.patch";
    recorder.attach(options);
    const HttpDownloadResult challenged = http_download(file_url(page), destination, options);
    require(recorder.notices.size() == 1 && recorder.notices.front().reason == "HTTP 403" &&
                recorder.notices.front().user_agent_profile == "browser",
            "an HTML page is retried like HTTP 403, with a browser User-Agent");
    require(challenged.stopped && !fs::exists(destination),
            "the stopped retry leaves no destination");
}

/// @brief Aborts the transfer when the stop predicate asks for it.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_stop_during_transfer(const fs::path &root)
{
    const fs::path source = write_file(root / "stop-source.bin", std::string(65536, 's'));
    const fs::path destination = root / "stop.bin";
    int retries = 0;
    HttpDownloadOptions options = local_options();
    options.retries = 2;
    options.should_stop = []
    {
        return true;
    };
    options.on_retry = [&retries](const DownloadRetry & /*retry*/)
    {
        ++retries;
    };
    const HttpDownloadResult result = http_download(file_url(source), destination, options);
    require(!result.ok && result.stopped && result.error == "stopped by request",
            "a stop request aborts the transfer");
    require(retries == 0 && !fs::exists(destination),
            "an aborted transfer is not retried and leaves no destination");
}

/// @brief Downloads over HTTP with the rotating and with a fixed User-Agent.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_http_success(const fs::path &root)
{
    const std::string body = "hello over http\n";
    ScriptedHttpServer server({{.body = body}, {.body = body}});
    const fs::path destination = root / "http.txt";

    long long last_total = -1;
    long long last_now = -1;
    HttpDownloadOptions options;
    options.retries = 0;
    options.on_progress = [&last_total, &last_now](long long total, long long now)
    {
        last_total = total;
        last_now = now;
    };
    const std::string url = server.url("/hello.txt");
    const HttpDownloadResult result = http_download(url, destination, options);
    require(result.ok && result.http_code == 200 && result.served_url == url,
            "an HTTP download succeeds with status 200");
    require(result.size == body.size() && read_file(destination) == body,
            "the destination holds the response body");
    require(std::cmp_equal(last_total, body.size()) && last_now == last_total,
            "progress reports the announced size and, at the end, the whole body");

    HttpDownloadOptions fixed;
    fixed.retries = 0;
    fixed.user_agent = "alfs-next-test/1.0";
    require(http_download(server.url("/fixed.txt"), destination, fixed).ok,
            "a download with a fixed User-Agent succeeds");
    server.join_and_rethrow();
    require(server.paths() == std::vector<std::string>{"/hello.txt", "/fixed.txt"},
            "each download makes one request");
    require(server.user_agents().size() == 2 && server.user_agents().front().starts_with("Wget/") &&
                server.user_agents().back() == "alfs-next-test/1.0",
            "the first attempt identifies as Wget unless the User-Agent is fixed");
}

/// @brief Retries the statuses worth repeating, with Retry-After on 429 and 503 only.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_http_statuses(const fs::path &root)
{
    const fs::path destination = root / "status.out";

    ScriptedHttpServer missing({{.status = "404 Not Found"}});
    int retries = 0;
    HttpDownloadOptions options;
    options.retries = 2;
    options.on_retry = [&retries](const DownloadRetry & /*retry*/)
    {
        ++retries;
    };
    const HttpDownloadResult gone =
        http_download(missing.url("/gone.tar.xz"), destination, options);
    missing.join_and_rethrow();
    require(!gone.ok && gone.http_code == 404 && retries == 0,
            "a 404 from the requested server is not retried");
    require(!fs::exists(destination), "a failed download leaves no destination");

    HttpDownloadResult result;
    ScriptedHttpServer busy(
        {{.status = "503 Service Unavailable", .headers = "Retry-After: 7\r\n"}});
    const DownloadRetry unavailable = first_retry(busy, "/busy.tar.xz", destination, result);
    require(unavailable.reason == "HTTP 503" && unavailable.delay_seconds == 7,
            "a 503 is retried after its Retry-After");
    require(result.stopped && result.http_code == 503 && !fs::exists(destination),
            "the stopped retry keeps the last status and leaves no destination");

    ScriptedHttpServer limited(
        {{.status = "429 Too Many Requests", .headers = "Retry-After: 600\r\n"}});
    require(first_retry(limited, "/limited.tar.xz", destination, result).delay_seconds == 60,
            "a Retry-After longer than a minute is cut to 60 seconds");

    ScriptedHttpServer failing(
        {{.status = "500 Internal Server Error", .headers = "Retry-After: 30\r\n"}});
    const DownloadRetry server_error = first_retry(failing, "/failing.tar.xz", destination, result);
    require(server_error.reason == "HTTP 500" && server_error.delay_seconds == 2,
            "a 500 is retried after the back-off, whatever its Retry-After");

    ScriptedHttpServer redirector(
        {{.status = "302 Found", .headers = "Location: /mirror/pkg.tar.xz\r\n"},
         {.status = "404 Not Found"}});
    const DownloadRetry moved =
        first_retry(redirector, "/redirect/pkg.tar.xz", destination, result);
    const std::string mirror = redirector.url("/mirror/pkg.tar.xz");
    require(moved.redirected && moved.reason == "HTTP 404" && moved.served_url == mirror,
            "a 404 from a redirected-to mirror is retried");
    require(result.served_url == mirror, "the result names the mirror that answered");
}

/// @brief Fails on a redirect to `file://` and on an empty HTTP body.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_http_unusable_answers(const fs::path &root)
{
    const fs::path destination = root / "unusable.out";
    const fs::path secret = write_file(root / "secret.txt", "local secret\n");
    ScriptedHttpServer sneaky(
        {{.status = "302 Found", .headers = "Location: " + file_url(secret) + "\r\n"}});
    int retries = 0;
    HttpDownloadOptions allowing = local_options();
    allowing.retries = 2;
    allowing.on_retry = [&retries](const DownloadRetry & /*retry*/)
    {
        ++retries;
    };
    const HttpDownloadResult redirected =
        http_download(sneaky.url("/redirect/secret.txt"), destination, allowing);
    sneaky.join_and_rethrow();
    require(!redirected.ok && retries == 0,
            "a redirect to file:// fails without a retry, even when file:// is allowed");
    require(!fs::exists(destination), "a redirect never copies a local file");

    ScriptedHttpServer empty({{.status = "200 OK"}});
    HttpDownloadOptions once;
    once.retries = 0;
    const HttpDownloadResult nothing = http_download(empty.url("/empty.tar.xz"), destination, once);
    empty.join_and_rethrow();
    require(!nothing.ok && nothing.http_code == 200 &&
                nothing.error == "the server sent an empty body (HTTP 200, 0 bytes)",
            "an empty HTTP body fails the download and names the status");
    require(!fs::exists(destination), "an empty HTTP body leaves no destination");
}

/// @brief Sends GITHUB_TOKEN only to the API base, and not across a redirect to another host.
///
/// @details The header is observed on the wire by the scripted servers: an API request
/// under the configured base carries it, a download outside the base does not, and a
/// redirect from the API host name (127.0.0.1) to another (localhost) loses it, which
/// is libcurl's stripping of Authorization headers on a cross-host redirect.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_github_token_on_wire(const fs::path &root)
{
    unsetenv("GITHUB_TOKEN");              // NOLINT(concurrency-mt-unsafe)
    unsetenv("GH_TOKEN");                  // NOLINT(concurrency-mt-unsafe)
    setenv("GITHUB_TOKEN", "tok-wire", 1); // NOLINT(concurrency-mt-unsafe)
    const fs::path destination = root / "token.out";
    ScriptedHttpServer assets({{.body = "asset-body"}});
    const auto localhost_url = [](const std::string &url)
    {
        const std::string loopback = "127.0.0.1";
        std::string renamed = url;
        renamed.replace(renamed.find(loopback), loopback.size(), "localhost");
        return renamed;
    };
    ScriptedHttpServer api(
        {{.body = "api-body"},
         {.body = "plain-body"},
         {.status = "302 Found",
          .headers = "Location: " + localhost_url(assets.url("/asset")) + "\r\n"}});
    HttpDownloadOptions options;
    options.retries = 0;
    options.github_api_base = api.url("/api");
    require(http_download(api.url("/api/repos/x/releases"), destination, options).ok,
            "an API download succeeds with a token set");
    require(http_download(api.url("/file.txt"), destination, options).ok,
            "a download outside the API base succeeds with a token set");
    require(http_download(api.url("/api/redirect"), destination, options).ok,
            "a redirect from the API to another host succeeds with a token set");
    api.join_and_rethrow();
    assets.join_and_rethrow();
    require(api.authorizations().size() == 3 && api.authorizations().front() == "Bearer tok-wire",
            "the API request carries the token");
    require(api.authorizations().at(1).empty(), "a download outside the API base is anonymous");
    require(!api.authorizations().at(2).empty(), "the redirecting API request carried the token");
    require(assets.authorizations().size() == 1 && assets.authorizations().front().empty(),
            "the redirect to another host carries no token");
    unsetenv("GITHUB_TOKEN"); // NOLINT(concurrency-mt-unsafe)
}

/// @brief Asks a loopback server for file sizes with HEAD requests.
/// @throws std::runtime_error If a check fails.
void test_content_length()
{
    ScriptedHttpServer server({{.body = std::string(1234, 'x')}, {.status = "404 Not Found"}});
    require(http_content_length(server.url("/sized.tar.xz")) == 1234,
            "a HEAD request reports the Content-Length");
    require(http_content_length(server.url("/gone.tar.xz")) == -1,
            "a failed HEAD request reports -1");
    server.join_and_rethrow();
    require(server.methods() == std::vector<std::string>{"HEAD", "HEAD"} &&
                server.paths() == std::vector<std::string>{"/sized.tar.xz", "/gone.tar.xz"},
            "each size query is one HEAD request");
}
} // namespace

/// @brief Runs the HTTP download tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const alfs::test::TempDir root("alfs-next-http-download");
    cases.run("downloadable_schemes", test_downloadable_schemes);
    cases.run("refused_url", [&] { test_refused_url(root.path()); });
    cases.run("local_download", [&] { test_local_download(root.path()); });
    cases.run("missing_local_file", [&] { test_missing_local_file(root.path()); });
    cases.run("unwritable_destination", [&] { test_unwritable_destination(root.path()); });
    cases.run("empty_download", [&] { test_empty_download(root.path()); });
    cases.run("content_check", [&] { test_content_check(root.path()); });
    cases.run("stop_during_transfer", [&] { test_stop_during_transfer(root.path()); });
    cases.run("http_success", [&] { test_http_success(root.path()); });
    cases.run("http_statuses", [&] { test_http_statuses(root.path()); });
    cases.run("http_unusable_answers", [&] { test_http_unusable_answers(root.path()); });
    cases.run("content_length", test_content_length);
    cases.run("github_token_on_wire", [&] { test_github_token_on_wire(root.path()); });
    return cases.finish();
}
