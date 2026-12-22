/// @file test_source_fetch.cpp
/// @brief fetch_source_file() and the file checks it relies on, with local files and a
///        loopback server instead of the network.

#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/SourceFetch.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <cstdint>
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

using alfs::core::SourceArtifact;
using alfs::runner::fetch_source_file;
using alfs::runner::group_url;
using alfs::runner::source_file_problem;
using alfs::runner::SourceFetchHooks;
using alfs::runner::SourceFetchOptions;
using alfs::runner::SourceFetchResult;
using alfs::test::require;
using alfs::test::ScriptedHttpServer;

/// @brief SHA-256 of "hello\n".
constexpr std::string_view kHelloSha256 =
    "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03";

/// @brief MD5 of "hello\n".
constexpr std::string_view kHelloMd5 = "b1946ac92492d2347c6235b4d2611184";

/// @brief Message prefix the fetches of this test pass.
constexpr std::string_view kTag = "[TEST]";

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

/// @brief Gives the `file://` URL of a local path.
/// @param path Absolute path.
/// @return `file://` followed by @p path.
/// @throws None.
std::string file_url(const fs::path &path)
{
    return "file://" + path.string();
}

/// @brief Builds a source artifact.
/// @param url Download URL; empty for none.
/// @param filename File name.
/// @param hash_algo Checksum algorithm; empty for none.
/// @param checksum Expected checksum; empty for none.
/// @return The artifact.
/// @throws None.
SourceArtifact make_artifact(std::string url, std::string filename, std::string hash_algo = {},
                             std::string checksum = {})
{
    SourceArtifact artifact;
    artifact.url = std::move(url);
    artifact.filename = std::move(filename);
    artifact.hash_algo = std::move(hash_algo);
    artifact.checksum = std::move(checksum);
    return artifact;
}

/// @brief Everything the hooks of one fetch reported.
struct HookLog
{
    /// @brief URL of each transfer, in order.
    std::vector<std::string> started;
    /// @brief Whether each transfer gave a usable file, and its size.
    std::vector<std::pair<bool, std::uintmax_t>> finished;
    /// @brief Message lines.
    std::vector<std::string> lines;
    /// @brief Number of progress reports.
    int progress_reports = 0;

    /// @brief Gives hooks that record into this log.
    /// @return Hooks referring to this object.
    /// @throws None.
    SourceFetchHooks hooks()
    {
        SourceFetchHooks hooks;
        hooks.attempt_started = [this](const std::string &url)
        {
            started.push_back(url);
        };
        hooks.progress = [this](long long /*total*/, long long /*now*/)
        {
            ++progress_reports;
        };
        hooks.attempt_finished = [this](bool usable, std::uintmax_t size)
        {
            finished.emplace_back(usable, size);
        };
        hooks.log = [this](const std::string &line)
        {
            lines.push_back(line);
        };
        return hooks;
    }
};

/// @brief Gives the group URL and refuses to fetch a file without one.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_missing_url(const fs::path &root)
{
    const SourceArtifact unnamed = make_artifact("", "fix.patch");
    const SourceArtifact first = make_artifact("https://example.org/a/fix.patch", "fix.patch");
    const SourceArtifact second = make_artifact("https://example.org/b/fix.patch", "fix.patch");
    require(group_url({&unnamed, &first, &second}) == first.url,
            "the URL of a group is the first URL one of its artifacts has");
    require(group_url({&unnamed}).empty() && group_url({}).empty(),
            "a group without a URL has none");

    HookLog log;
    const fs::path part = root / "no-url.part";
    const SourceFetchResult result =
        fetch_source_file("fix.patch", {&unnamed}, part, SourceFetchOptions{}, log.hooks(), kTag);
    require(!result.ok && result.failures == "no download URL" && result.served_url.empty(),
            "a file without a download URL cannot be fetched");
    require(log.started.empty() && log.lines.empty() && !fs::exists(part),
            "a file without a URL is never requested");
}

/// @brief Explains why a local file cannot serve its artifacts.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_source_file_problem(const fs::path &root)
{
    const fs::path hello = write_file(root / "problem-hello.txt", "hello\n");
    const fs::path empty = write_file(root / "problem-empty.txt", "");
    const SourceArtifact unchecked = make_artifact("", "hello.txt");
    const SourceArtifact sha =
        make_artifact("", "hello.txt", "SHA256",
                      "5891B5B522D5DF086D0FF0B110FBD9D21BB4FC7163AF34D08286A2E846F6BE03");
    const SourceArtifact md5 = make_artifact("", "hello.txt", "md5", std::string(kHelloMd5));
    const SourceArtifact algorithm_only = make_artifact("", "hello.txt", "sha256");
    const SourceArtifact wrong_md5 =
        make_artifact("", "hello.txt", "md5", "00000000000000000000000000000000");

    require(source_file_problem({&unchecked}, hello).empty() &&
                source_file_problem({&sha, &md5, &algorithm_only}, hello).empty(),
            "a non-empty file that matches every recorded checksum, in any case, is usable");
    require(source_file_problem({&unchecked}, empty) == "the file is empty (0 bytes)",
            "an empty file is never usable, even without a checksum");
    require(source_file_problem({&sha}, root / "problem-missing.txt")
                .starts_with("cannot read its size: "),
            "a missing file is not usable");
    require(source_file_problem({&sha, &wrong_md5}, hello) ==
                "checksum mismatch: expected 00000000000000000000000000000000, got " +
                    std::string(kHelloMd5),
            "every checksum of the group must match");

    const SourceArtifact sha1 =
        make_artifact("", "hello.txt", "sha1", "f572d396fae9206628714fb2ce00f72e94f2258f");
    std::string message;
    try
    {
        static_cast<void>(source_file_problem({&sha1}, hello));
    }
    catch (const std::runtime_error &error)
    {
        message = error.what();
    }
    require(message == "Unsupported checksum algorithm 'sha1'.",
            "an unsupported checksum algorithm throws");
}

/// @brief Fetches a local file whose checksums match, reporting through the hooks.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_local_fetch(const fs::path &root)
{
    const fs::path source = write_file(root / "local-hello.txt", "hello\n");
    const SourceArtifact sha =
        make_artifact(file_url(source), "hello.txt", "sha256", std::string(kHelloSha256));
    const SourceArtifact md5 = make_artifact("", "hello.txt", "md5", std::string(kHelloMd5));
    SourceFetchOptions options;
    options.allow_file_urls = true;
    HookLog log;
    const fs::path part = root / "local.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&md5, &sha}, part, options, log.hooks(), kTag);
    require(result.ok && result.failures.empty() && result.served_url == sha.url,
            "a local file whose checksums match is fetched from the group URL");
    require(read_file(part) == "hello\n", "the temporary path holds the fetched file");
    require(log.started == std::vector<std::string>{sha.url} &&
                log.finished == std::vector<std::pair<bool, std::uintmax_t>>{{true, 6}} &&
                log.lines.empty(),
            "one usable six-byte transfer is reported, without messages");
}

/// @brief Falls back from a mirror with a wrong file to upstream, naming the mirror's problem.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_mirror_fallback(const fs::path &root)
{
    fs::create_directories(root / "fallback-mirror");
    fs::create_directories(root / "fallback-upstream");
    write_file(root / "fallback-mirror" / "hello.txt", "stale\n");
    write_file(root / "fallback-upstream" / "hello.txt", "hello\n");
    const std::string mirror = file_url(root / "fallback-mirror") + "/";
    const std::string upstream = file_url(root / "fallback-upstream") + "/";
    const SourceArtifact sha =
        make_artifact(upstream + "hello.txt", "hello.txt", "sha256", std::string(kHelloSha256));
    SourceFetchOptions options;
    options.allow_file_urls = true;
    options.mirrors.emplace(upstream, mirror);
    HookLog log;
    const fs::path part = root / "fallback.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&sha}, part, options, log.hooks(), kTag);
    require(result.ok && result.served_url == upstream + "hello.txt" &&
                read_file(part) == "hello\n",
            "a wrong file on the mirror falls back to upstream");
    require(log.started == std::vector<std::string>{mirror + "hello.txt", upstream + "hello.txt"},
            "the mirror is tried before upstream");
    require(log.finished.size() == 2 && !log.finished.front().first && log.finished.back().first,
            "the mirror's file is reported unusable and upstream's usable");
    require(log.lines.size() == 1 &&
                log.lines.front().starts_with(
                    "[TEST] hello.txt from " + mirror + "hello.txt is unusable (checksum " +
                    "mismatch: expected " + std::string(kHelloSha256) + ", got ") &&
                log.lines.front().ends_with("); trying the next URL"),
            "the tagged log names the mirror's problem before the next URL is tried");
}

/// @brief Reports every candidate's problem when none works and removes the temporary file.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_all_candidates_fail(const fs::path &root)
{
    fs::create_directories(root / "failing-mirror");
    fs::create_directories(root / "failing-upstream");
    write_file(root / "failing-upstream" / "hello.txt", "");
    const std::string mirror = file_url(root / "failing-mirror") + "/hello.txt";
    const std::string upstream = file_url(root / "failing-upstream") + "/hello.txt";
    const SourceArtifact sha =
        make_artifact(upstream, "hello.txt", "sha256", std::string(kHelloSha256));
    SourceFetchOptions options;
    options.allow_file_urls = true;
    options.retries = 0;
    options.mirrors.emplace(file_url(root / "failing-upstream"), file_url(root / "failing-mirror"));
    HookLog log;
    const fs::path part = root / "failing.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&sha}, part, options, log.hooks(), kTag);
    require(!result.ok && result.served_url.empty(), "no candidate gives a usable file");
    require(result.failures.starts_with(mirror + ": Unable to download hello.txt: ") &&
                result.failures.ends_with("; " + upstream +
                                          ": Unable to download hello.txt: the download was "
                                          "empty (0 bytes)."),
            "the failures name each URL with its reason");
    require(log.started == std::vector<std::string>{mirror, upstream} &&
                log.finished ==
                    std::vector<std::pair<bool, std::uintmax_t>>{{false, 0}, {false, 0}},
            "each candidate is tried once in a single round of local URLs");
    require(log.lines.size() == 1 &&
                log.lines.front().starts_with("[TEST] hello.txt from " + mirror + " is unusable ("),
            "only the move to the next URL is logged");
    require(!fs::exists(part), "a failed fetch leaves no temporary file");
}

/// @brief Refuses a `file://` source unless the options allow it, without a transfer.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_file_url_refused(const fs::path &root)
{
    const fs::path source = write_file(root / "refused-hello.txt", "hello\n");
    const SourceArtifact sha =
        make_artifact(file_url(source), "hello.txt", "sha256", std::string(kHelloSha256));
    HookLog log;
    const fs::path part = root / "refused.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&sha}, part, SourceFetchOptions{}, log.hooks(), kTag);
    require(!result.ok && result.failures == sha.url + ": not an http://, https://, or ftp:// URL",
            "a file:// source is refused by default");
    require(log.started.empty() && log.finished.empty() && !fs::exists(part),
            "a refused source starts no transfer");
}

/// @brief Stops after the first candidate when the stop predicate asks for it.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_stop_request(const fs::path &root)
{
    fs::create_directories(root / "stop-mirror");
    fs::create_directories(root / "stop-upstream");
    write_file(root / "stop-mirror" / "hello.txt", "hello\n");
    write_file(root / "stop-upstream" / "hello.txt", "hello\n");
    const std::string mirror = file_url(root / "stop-mirror") + "/hello.txt";
    const SourceArtifact sha = make_artifact(file_url(root / "stop-upstream") + "/hello.txt",
                                             "hello.txt", "sha256", std::string(kHelloSha256));
    SourceFetchOptions options;
    options.allow_file_urls = true;
    options.mirrors.emplace(file_url(root / "stop-upstream"), file_url(root / "stop-mirror"));
    options.should_stop = []
    {
        return true;
    };
    HookLog log;
    const fs::path part = root / "stop.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&sha}, part, options, log.hooks(), kTag);
    require(!result.ok &&
                result.failures == mirror + ": Unable to download hello.txt: stopped by request.",
            "a stop request ends the fetch with the interrupted candidate");
    require(log.started == std::vector<std::string>{mirror} && log.lines.empty(),
            "no further URL is tried after a stop request");
    require(!fs::exists(part), "a stopped fetch leaves no temporary file");
}

/// @brief Tries an HTTP URL again in later rounds and takes the file from the third.
/// @param root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_rounds(const fs::path &root)
{
    ScriptedHttpServer server(
        {{.status = "404 Not Found"}, {.status = "404 Not Found"}, {.body = "hello\n"}});
    const SourceArtifact sha =
        make_artifact(server.url("/hello.txt"), "hello.txt", "sha256", std::string(kHelloSha256));
    SourceFetchOptions options;
    options.retries = 1;
    options.round_wait = 0;
    HookLog log;
    const fs::path part = root / "rounds.part";
    const SourceFetchResult result =
        fetch_source_file("hello.txt", {&sha}, part, options, log.hooks(), kTag);
    server.join_and_rethrow();
    require(result.ok && result.served_url == sha.url && result.failures.empty() &&
                read_file(part) == "hello\n",
            "a URL that failed is tried again in the next rounds");
    require(server.paths().size() == 3 && log.started.size() == 3,
            "each round requests the URL once");
    require(log.lines ==
                std::vector<std::string>{
                    "[TEST] No URL gave a usable hello.txt; trying them all again in 0s "
                    "(round 2/3)",
                    "[TEST] No URL gave a usable hello.txt; trying them all again in 0s "
                    "(round 3/3)"},
            "each new round is announced");
    require(log.progress_reports > 0, "the transfer reports its progress");
}
} // namespace

/// @brief Runs the source fetch tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const alfs::test::TempDir root("alfs-next-source-fetch");
    cases.run("missing_url", [&] { test_missing_url(root.path()); });
    cases.run("source_file_problem", [&] { test_source_file_problem(root.path()); });
    cases.run("local_fetch", [&] { test_local_fetch(root.path()); });
    cases.run("mirror_fallback", [&] { test_mirror_fallback(root.path()); });
    cases.run("all_candidates_fail", [&] { test_all_candidates_fail(root.path()); });
    cases.run("file_url_refused", [&] { test_file_url_refused(root.path()); });
    cases.run("stop_request", [&] { test_stop_request(root.path()); });
    cases.run("rounds", [&] { test_rounds(root.path()); });
    return cases.finish();
}
