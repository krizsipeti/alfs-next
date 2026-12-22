/// @file test_source_downloads.cpp
/// @brief Source downloads: checksums, retries, mirrors, the source cache, and content checks.

#include "alfs/core/BuildStep.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/DownloadContent.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "TestBuildPlan.hpp"
#include "TestHttpServer.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::test::create_source_archive;
using alfs::test::make_host_package;
using alfs::test::make_plan;
using alfs::test::read_text;
using alfs::test::require;
using alfs::test::run_plan;
using alfs::test::run_plan_with_options;
using alfs::test::run_quiet;
using alfs::test::ScriptedHttpServer;
using alfs::test::ScriptedResponse;

/// @brief Downloads one text source through a scripted server and captures the output.
///
/// @param root Build directory of the case.
/// @param server Server answering the requests.
/// @param round_wait Seconds between rounds over every URL.
/// @param output Receives everything the build printed.
/// @return Whether the build succeeded.
/// @throws std::runtime_error If the server failed.
bool fetch_from_script(const fs::path &root, ScriptedHttpServer &server, long round_wait,
                       std::string &output)
{
    auto package = make_host_package("test:mirror-source");
    package.artifacts.push_back(
        {server.url("/redirect/mirror-source.txt"), "mirror-source.txt", "sha256",
         "e83770d0d7c85c3c5c01d49cb4dfe252d7abc2a3616867f388bbc87f978b52e3", false});
    package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -s \"$LFS/sources/mirror-source.txt\""}, false});
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.download_retries = 1;
    options.download_round_wait = round_wait;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        succeeded = run_plan_with_options(root, make_plan(package), options);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    output = captured.str();
    server.join_and_rethrow();
    return succeeded;
}

/// @brief Runs a plan like run_quiet(), capturing standard error instead.
/// @param root Build root.
/// @param node Single package to build.
/// @param errors Receives the captured standard error.
/// @return True when the build succeeds.
/// @throws std::runtime_error If the executor fails unexpectedly.
bool run_capturing_errors(const fs::path &root, const alfs::core::PackageNode &node,
                          std::string &errors)
{
    const std::ostringstream captured;
    std::streambuf *original = std::cerr.rdbuf(captured.rdbuf());
    std::string output;
    bool succeeded = false;
    try
    {
        succeeded = run_quiet(root, node, {}, output);
    }
    catch (...)
    {
        std::cerr.rdbuf(original);
        throw;
    }
    std::cerr.rdbuf(original);
    errors = captured.str();
    return succeeded;
}

/// @brief Verifies sha256 and md5 sources, downloads a missing one, and logs the build.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_checksums_and_download_output(const fs::path &test_root)
{
    const fs::path checksum_root = test_root / "checksums";
    const fs::path sources = checksum_root / "rootfs" / "sources";
    fs::create_directories(sources);

    {
        std::ofstream sha_file(sources / "sha256.txt");
        sha_file << "hello\n";
        std::ofstream md5_file(sources / "md5.txt");
        md5_file << "hello\n";
        std::ofstream download_source(test_root / "download-source.txt");
        download_source << "downloaded\n";
    }

    auto checksum_node = make_host_package("test:checksums");
    checksum_node.artifacts = {
        {"", "sha256.txt", "sha256",
         "5891B5B522D5DF086D0FF0B110FBD9D21BB4FC7163AF34D08286A2E846F6BE03", false},
        {"", "md5.txt", "md5", "b1946ac92492d2347c6235b4d2611184", false},
        {"file://" + (test_root / "download-source.txt").string(), "downloaded.txt", "sha256",
         "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6", false}};
    checksum_node.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'logged build output\\n'"}, false});
    const std::ostringstream download_output;
    std::streambuf *original_checksum_output = std::cout.rdbuf(download_output.rdbuf());
    bool checksums_succeeded = false;
    try
    {
        checksums_succeeded = run_plan(checksum_root, checksum_node);
    }
    catch (...)
    {
        std::cout.rdbuf(original_checksum_output);
        throw;
    }
    std::cout.rdbuf(original_checksum_output);
    require(checksums_succeeded, "Valid sha256/md5 artifacts should build");
    require(fs::is_regular_file(sources / "downloaded.txt"),
            "Missing artifacts should be downloaded into sources");
    require(download_output.str().find(
                "[FETCH] (1/1) downloaded.txt (test:checksums): 100% (11 B)") != std::string::npos,
            "Download output should identify the artifact, package, percentage, and full size");
    require(download_output.str().find("% Total") == std::string::npos &&
                download_output.str().find("Dload") == std::string::npos,
            "Download output should not emit raw curl progress table headers");
    const fs::path checksum_log = checksum_root / "logs" / "packages" / "test-checksums.log";
    require(fs::is_regular_file(checksum_log), "Build commands should write per-package logs");
    {
        std::ifstream package_log(checksum_log);
        const std::string contents((std::istreambuf_iterator<char>(package_log)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("logged build output") != std::string::npos,
                "Per-package logs should contain build stdout");
        require(download_output.str().find("logged build output") == std::string::npos,
                "Quiet builds should not stream full command output to the terminal");
    }
}

/// @brief Rejects an HTML challenge page and retries the download with a browser User-Agent.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_html_challenge_retry(const fs::path &test_root)
{
    const fs::path html_retry_root = test_root / "html-retry";
    const fs::path archive_fixtures = html_retry_root / "archive-fixtures";
    fs::create_directories(archive_fixtures);
    create_source_archive(archive_fixtures, "valid-source", "valid-source.tar.gz", "-czf");
    std::ifstream valid_archive_file(archive_fixtures / "valid-source.tar.gz", std::ios::binary);
    const std::string valid_archive((std::istreambuf_iterator<char>(valid_archive_file)),
                                    std::istreambuf_iterator<char>());
    require(!valid_archive.empty(), "The HTTP retry fixture archive should not be empty");

    auto html_retry_package = make_host_package("test:html-challenge-retry");
    ScriptedHttpServer html_server(
        {{.body = "<!DOCTYPE html><html><body>Challenge</body></html>"}, {.body = valid_archive}});
    html_retry_package.artifacts.push_back(
        {html_server.url("/challenge.tar.gz"), "challenge.tar.gz", "", "", false});
    html_retry_package.steps.push_back({alfs::core::CommandRole::Build,
                                        {"test -f README && touch \"$LFS/html-retry-succeeded\""},
                                        false});
    const std::ostringstream html_retry_output;
    std::vector<std::string> observed_user_agents;
    bool html_retry_succeeded = false;
    {
        std::streambuf *original_output = std::cout.rdbuf(html_retry_output.rdbuf());
        try
        {
            html_retry_succeeded = run_plan(html_retry_root / "build", html_retry_package);
            if (html_retry_succeeded)
            {
                html_server.join_and_rethrow();
                observed_user_agents = html_server.user_agents();
            }
        }
        catch (...)
        {
            std::cout.rdbuf(original_output);
            throw;
        }
        std::cout.rdbuf(original_output);
    }
    require(html_retry_succeeded,
            "An HTML challenge payload should be rejected and retried as an archive");
    require(observed_user_agents.size() == 2 && observed_user_agents[0] == "Wget/1.21.4" &&
                observed_user_agents[1] == "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) "
                                           "Gecko/20100101 Firefox/136.0",
            "The HTML challenge retry should rotate from Wget to Firefox User-Agent");
    require(html_retry_output.str().find("[FETCH] Retrying challenge.tar.gz after HTTP 403") !=
                    std::string::npos &&
                html_retry_output.str().find("using browser User-Agent") != std::string::npos,
            "HTML challenge retries should report a 403-style error and browser User-Agent");
    require(fs::is_regular_file(html_retry_root / "build" / "rootfs" / "html-retry-succeeded"),
            "The retried valid archive should be extracted and built");
}

/// @brief Downloads the sources of two packages, one file shared by both, only once each.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_parallel_downloads(const fs::path &test_root)
{
    const fs::path parallel_root = test_root / "parallel-downloads";
    const fs::path parallel_sources = test_root / "parallel-fixtures";
    fs::create_directories(parallel_sources);
    {
        std::ofstream first(parallel_sources / "parallel-one.txt");
        first << "parallel one\n";
        std::ofstream second(parallel_sources / "parallel-two.txt");
        second << "parallel two\n";
        std::ofstream shared(parallel_sources / "shared-source.txt");
        shared << "shared source\n";
    }
    const auto file_url = [&](const std::string &filename)
    {
        return "file://" + (parallel_sources / filename).string();
    };
    auto parallel_first = make_host_package("test:parallel-first");
    parallel_first.artifacts = {
        {file_url("parallel-one.txt"), "parallel-one.txt", "sha256",
         "0375b65eb10da5a0cf43fcfeeb8f029a7490055a7e1a147355783e73671ebfdc", false},
        {file_url("shared-source.txt"), "shared-source.txt", "sha256",
         "8b7d1245751dfd361b7179995287595dde8973a3c5d48fed5db92e2514445fef", false}};
    auto parallel_second = make_host_package("test:parallel-second");
    parallel_second.artifacts = {
        {file_url("parallel-two.txt"), "parallel-two.txt", "sha256",
         "0bc42832c39693eb17100f63c890d42209fcaa98c13fa4e834fa5c04fe4557fa", false},
        {file_url("shared-source.txt"), "shared-source.txt", "sha256",
         "8b7d1245751dfd361b7179995287595dde8973a3c5d48fed5db92e2514445fef", false}};
    auto parallel_plan = make_plan(parallel_first);
    parallel_plan.execution_order.push_back(parallel_second.node_id);
    parallel_plan.nodes.emplace(parallel_second.node_id, parallel_second);
    require(run_plan(parallel_root, parallel_plan),
            "Multiple missing source artifacts should download and verify");
    const fs::path parallel_downloaded = parallel_root / "rootfs" / "sources";
    require(fs::is_regular_file(parallel_downloaded / "parallel-one.txt") &&
                fs::is_regular_file(parallel_downloaded / "parallel-two.txt") &&
                fs::is_regular_file(parallel_downloaded / "shared-source.txt"),
            "Parallel downloads should deduplicate shared filenames and save each artifact");
}

/// @brief Fetches a package's sources only when it is about to build.
///
/// @details The package before one whose source cannot be downloaded still builds
/// and is checkpointed; the failing package records why in its log.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_sources_fetched_when_needed(const fs::path &test_root)
{
    const fs::path just_in_time_root = test_root / "just-in-time-order";
    auto first_package = make_host_package("test:first-before-fetch");
    first_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"touch \"$LFS/first-package-completed\""}, false});
    auto second_package = make_host_package("test:unreachable-source");
    second_package.artifacts.push_back({"file://" + (test_root / "unreachable-source.txt").string(),
                                        "unreachable-source.txt", "", "", false});
    second_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"touch \"$LFS/second-package-ran\""}, false});
    auto just_in_time_plan = make_plan(first_package);
    just_in_time_plan.execution_order.push_back(second_package.node_id);
    just_in_time_plan.nodes.emplace(second_package.node_id, second_package);
    const std::ostringstream just_in_time_output;
    std::streambuf *original_jit_output = std::cout.rdbuf(just_in_time_output.rdbuf());
    bool missing_second_source_rejected = false;
    try
    {
        missing_second_source_rejected = !run_plan(just_in_time_root, just_in_time_plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_jit_output);
        throw;
    }
    std::cout.rdbuf(original_jit_output);
    require(missing_second_source_rejected,
            "The second package should fail when its source cannot be downloaded");
    {
        std::ifstream log(just_in_time_root / "logs" / "packages" / "test-unreachable-source.log");
        const std::string contents((std::istreambuf_iterator<char>(log)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("Failed preparing sources for test:unreachable-source") !=
                    std::string::npos,
                "A source failure should be written to the package log");
    }
    require(fs::is_regular_file(just_in_time_root / "rootfs" / "first-package-completed"),
            "The first package should complete before the second package fetches sources");
    require(just_in_time_output.str().find("[OK]    test:first-before-fetch finished") <
                just_in_time_output.str().find("[FETCH] (0/1) Downloading"),
            "The first package completion should precede the second package fetch");
    {
        std::ifstream checkpoint_file(just_in_time_root / "logs" / "build-state.json");
        nlohmann::json checkpoint;
        checkpoint_file >> checkpoint;
        require(checkpoint["packages"]["test:first-before-fetch"]["status"] == "completed",
                "The first package should be checkpointed before the second fetch fails");
        require(checkpoint["packages"]["test:unreachable-source"]["status"] == "failed",
                "A package whose sources fail should be checkpointed as failed");
    }
}

/// @brief Fills the persistent source cache, uses it, repairs it, and skips it on resume.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_persistent_cache(const fs::path &test_root)
{
    const fs::path cache_root = test_root / "persistent-cache";
    const fs::path source_cache = cache_root / "cache";
    const fs::path cache_source = cache_root / "cache-source.txt";
    fs::create_directories(cache_root);
    {
        std::ofstream source(cache_source);
        source << "downloaded\n";
    }
    auto cache_package = make_host_package("test:persistent-cache");
    cache_package.artifacts.push_back(
        {"file://" + cache_source.string(), "cached-source.txt", "sha256",
         "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6", false});
    cache_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -f \"$LFS/sources/cached-source.txt\""}, false});
    const auto cache_plan = make_plan(cache_package);
    require(run_plan(cache_root / "first-build", cache_plan, false, source_cache),
            "The first cached-source build should download and complete");
    require(fs::is_regular_file(source_cache / "cached-source.txt"),
            "A verified download should populate the persistent source cache");
    {
        std::ifstream checkpoint_file(cache_root / "first-build" / "logs" / "build-state.json");
        nlohmann::json checkpoint;
        checkpoint_file >> checkpoint;
        require(!checkpoint.contains("cache_dir"),
                "The source cache path must not enter build environment checkpoints");
    }
    require(run_plan(cache_root / "first-build", cache_plan, true, cache_root / "different-cache"),
            "Changing cache_dir must not invalidate an existing resume checkpoint");
    fs::remove(cache_source);

    const std::ostringstream cache_hit_output;
    std::streambuf *original_cache_output = std::cout.rdbuf(cache_hit_output.rdbuf());
    bool cache_hit_succeeded = false;
    try
    {
        cache_hit_succeeded =
            run_plan(cache_root / "clean-rootfs", cache_plan, false, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_cache_output);
        throw;
    }
    std::cout.rdbuf(original_cache_output);
    require(cache_hit_succeeded,
            "A clean rootfs should build from cache after its source URL becomes unavailable");
    require(cache_hit_output.str().find("[CACHE] Using cached cached-source.txt") !=
                std::string::npos,
            "A valid cached source should be logged as reused");
    {
        std::ifstream cached_source(source_cache / "cached-source.txt");
        std::string cached_contents;
        std::getline(cached_source, cached_contents);
        require(cached_contents == "downloaded",
                "The persistent cache should retain the verified source contents");
    }

    {
        std::ofstream corrupted_cache(source_cache / "cached-source.txt", std::ios::trunc);
        corrupted_cache << "corrupted cache\n";
    }
    const fs::path repaired_source = cache_root / "repair-source.txt";
    {
        std::ofstream source(repaired_source);
        source << "downloaded\n";
    }
    auto repair_package = cache_package;
    repair_package.node_id = "test:repair-cache";
    repair_package.artifacts.front().url = "file://" + repaired_source.string();
    const auto repair_plan = make_plan(repair_package);
    const std::ostringstream cache_repair_output;
    std::streambuf *original_repair_output = std::cout.rdbuf(cache_repair_output.rdbuf());
    bool cache_repair_succeeded = false;
    try
    {
        cache_repair_succeeded =
            run_plan(cache_root / "repair-build", repair_plan, false, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_repair_output);
        throw;
    }
    std::cout.rdbuf(original_repair_output);
    require(cache_repair_succeeded,
            "A checksum-invalid cache entry should be downloaded again from its source");
    require(cache_repair_output.str().find("[CACHE] Invalid cached cached-source.txt") !=
                    std::string::npos &&
                cache_repair_output.str().find("[FETCH]") != std::string::npos,
            "A corrupt cache entry should be evicted and the fresh download logged");
    {
        std::ifstream repaired_cache(source_cache / "cached-source.txt");
        std::string repaired_contents;
        std::getline(repaired_cache, repaired_contents);
        require(repaired_contents == "downloaded",
                "A successful re-download should repair the persistent cache entry");
    }

    const fs::path completed_source =
        cache_root / "first-build" / "rootfs" / "sources" / "cached-source.txt";
    fs::remove(completed_source);
    fs::remove(source_cache / "cached-source.txt");
    const std::ostringstream skipped_source_output;
    std::streambuf *original_skipped_source_output = std::cout.rdbuf(skipped_source_output.rdbuf());
    bool skipped_source_resume_succeeded = false;
    try
    {
        skipped_source_resume_succeeded =
            run_plan(cache_root / "first-build", cache_plan, true, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_skipped_source_output);
        throw;
    }
    std::cout.rdbuf(original_skipped_source_output);
    require(skipped_source_resume_succeeded,
            "A completed node should resume when its source and cache entries are absent");
    require(skipped_source_output.str().find("[SKIP]  test:persistent-cache") !=
                    std::string::npos &&
                skipped_source_output.str().find("[FETCH]") == std::string::npos &&
                skipped_source_output.str().find("[CACHE]") == std::string::npos,
            "A skipped node should not fetch or restore its source artifact");
    require(!fs::exists(completed_source) && !fs::exists(source_cache / "cached-source.txt"),
            "A skipped node should leave absent source and cache entries untouched");
}

/// @brief Fails a package whose download target is missing, leaving no partial file.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_missing_download(const fs::path &test_root)
{
    const fs::path missing_download_root = test_root / "missing-download";
    auto missing_download_node = make_host_package("test:missing-download");
    missing_download_node.artifacts.push_back(
        {"file://" + (test_root / "does-not-exist.tar.xz").string(), "does-not-exist.tar.xz", "",
         "", false});
    bool missing_download_rejected = false;
    {
        const std::ostringstream discarded_output;
        std::streambuf *saved_output = std::cout.rdbuf(discarded_output.rdbuf());
        try
        {
            missing_download_rejected = !run_plan(missing_download_root, missing_download_node);
        }
        catch (...)
        {
            std::cout.rdbuf(saved_output);
            throw;
        }
        std::cout.rdbuf(saved_output);
    }
    require(missing_download_rejected, "Missing download target must fail the package");
    require(
        !fs::exists(missing_download_root / "rootfs" / "sources" / "does-not-exist.tar.xz.part"),
        "Failed downloads must remove partial temporary files");
}

/// @brief Rejects a source with a wrong checksum and keeps it for inspection.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_corrupt_checksum(const fs::path &test_root)
{
    const fs::path corrupt_root = test_root / "corrupt";
    const fs::path corrupt_sources = corrupt_root / "rootfs" / "sources";
    fs::create_directories(corrupt_sources);
    {
        std::ofstream corrupt_file(corrupt_sources / "corrupt.txt");
        corrupt_file << "bad content\n";
    }
    auto corrupt_node = make_host_package("test:corrupt-checksum");
    corrupt_node.artifacts.push_back({"", "corrupt.txt", "sha256", std::string(64, '0'), false});
    const bool corrupted_checksum_rejected = !run_plan(corrupt_root, corrupt_node);
    require(corrupted_checksum_rejected, "Corrupted source checksums must be rejected");
    require(fs::is_regular_file(corrupt_sources / "corrupt.txt"),
            "A bad source without a download URL must be kept for the user to inspect");
}

/// @brief Checks that empty source, cache, and download files never reach the checksum.
///
/// @details An empty file in the sources directory and in the download cache is
/// deleted and fetched again; an empty mirror download falls back to upstream;
/// and when every URL gives an empty body the package fails with that reason.
///
/// @param test_root Scratch directory.
/// @throws std::runtime_error If an assertion fails.
void test_zero_byte_sources(const fs::path &test_root)
{
    const fs::path fixtures = test_root / "zero-byte-fixtures";
    fs::create_directories(fixtures / "mirror");
    fs::create_directories(fixtures / "upstream");
    std::ofstream(fixtures / "mirror" / "zero.txt").close();
    std::ofstream(fixtures / "upstream" / "zero.txt") << "downloaded\n";
    std::ofstream(fixtures / "empty.txt").close();
    const std::string good_sha = "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6";

    auto package = make_host_package("test:zero-byte");
    package.artifacts.push_back({"file://" + (fixtures / "upstream" / "zero.txt").string(),
                                 "zero.txt", "sha256", good_sha, false});
    package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -s \"$LFS/sources/zero.txt\""}, false});

    const fs::path stale_root = test_root / "zero-byte-stale";
    fs::create_directories(stale_root / "rootfs" / "sources");
    fs::create_directories(stale_root / "cache");
    std::ofstream(stale_root / "rootfs" / "sources" / "zero.txt").close();
    std::ofstream(stale_root / "cache" / "zero.txt").close();
    alfs::runner::BuildOptions cached;
    cached.allow_file_urls = true; // local fixtures
    cached.cache_dir = stale_root / "cache";
    std::string output;
    require(run_quiet(stale_root, package, cached, output),
            "Empty files in sources and in the cache should be fetched again");
    require(output.find("[SOURCE] Removed unusable zero.txt (the file is empty (0 bytes))") !=
                    std::string::npos &&
                output.find("[CACHE] Invalid cached zero.txt (the file is empty") !=
                    std::string::npos,
            "Dropping an empty source or cache file should say why");
    require(read_text(stale_root / "cache" / "zero.txt") == "downloaded\n",
            "The fresh download should replace the empty cache entry");

    alfs::runner::BuildOptions mirrored;
    mirrored.allow_file_urls = true; // local fixtures
    mirrored.mirrors.emplace("file://" + (fixtures / "upstream").string() + "/",
                             "file://" + (fixtures / "mirror").string() + "/");
    require(run_quiet(test_root / "zero-byte-mirror", package, mirrored, output),
            "An empty mirror download should fall back to upstream");
    require(output.find("is unusable (Unable to download zero.txt: the download was empty "
                        "(0 bytes).); trying the next URL") != std::string::npos,
            "An empty mirror download should be reported before the fallback");

    auto empty_package = make_host_package("test:zero-byte-only");
    empty_package.artifacts.push_back(
        {"file://" + (fixtures / "empty.txt").string(), "empty.txt", "", "", false});
    const fs::path empty_root = test_root / "zero-byte-only";
    require(!run_quiet(empty_root, empty_package, {}, output),
            "A source that only ever downloads empty must fail its package");
    const std::string log = read_text(empty_root / "logs" / "packages" / "test-zero-byte-only.log");
    require(log.find("Failed preparing sources for test:zero-byte-only") != std::string::npos &&
                log.find("the download was empty (0 bytes)") != std::string::npos,
            "The package log should give the real cause of an empty download");
    require(!fs::exists(empty_root / "rootfs" / "sources" / "empty.txt"),
            "An empty download must not be left in the sources directory");
}

/// @brief Checks the retries that make a redirector's broken mirror survivable.
///
/// @details A redirector (ftpmirror.gnu.org, downloads.sourceforge.net) sends
/// each request to another mirror. A 404 or a file with the wrong checksum from
/// the mirror it picked must lead to asking the redirector again, and a URL that
/// failed must be tried again in a later round.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a broken mirror or a short outage fails the download.
void test_mirror_redirect_retries(const fs::path &test_root)
{
    const std::string good = "mirror source\n";
    const auto redirect = [](std::string_view mirror)
    {
        return ScriptedResponse{.status = "302 Found",
                                .headers =
                                    "Location: /" + std::string(mirror) + "/mirror-source.txt\r\n"};
    };
    std::string output;

    ScriptedHttpServer missing(
        {redirect("a"), {.status = "404 Not Found"}, redirect("b"), {.body = good}});
    require(fetch_from_script(test_root / "mirror-404", missing, 0, output),
            "A file missing on the redirected-to mirror should be asked for again");
    require(missing.paths() ==
                std::vector<std::string>{"/redirect/mirror-source.txt", "/a/mirror-source.txt",
                                         "/redirect/mirror-source.txt", "/b/mirror-source.txt"},
            "The second request should reach another mirror");
    require(output.find("after HTTP 404 from " + missing.url("/a/mirror-source.txt")) !=
                std::string::npos,
            "The retry message should name the mirror that lacked the file");

    ScriptedHttpServer corrupt({redirect("a"), {.body = "stale\n"}, redirect("b"), {.body = good}});
    require(fetch_from_script(test_root / "mirror-checksum", corrupt, 0, output),
            "A wrong file from the redirected-to mirror should be asked for again");
    require(output.find("from mirror " + corrupt.url("/a/mirror-source.txt") +
                        " is unusable (checksum mismatch") != std::string::npos,
            "The output should name the mirror that sent the wrong file");

    ScriptedHttpServer outage({{.status = "404 Not Found"}, {.body = good}});
    require(fetch_from_script(test_root / "round", outage, 0, output),
            "A URL that failed should be tried again in the next round");
    require(output.find("trying them all again in 0s (round 2/3)") != std::string::npos,
            "The output should announce the next round");
}

/// @brief Checks that the build downloads only http://, https://, and ftp:// sources.
///
/// @details A file:// source is refused before any transfer unless
/// `allow_file_urls` is set, and a redirect never leads to file://, not even then.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a local file is read through a source URL.
void test_download_schemes(const fs::path &test_root)
{
    const fs::path secret = test_root / "secret.txt";
    std::ofstream(secret) << "local file\n";

    auto local = make_host_package("test:file-scheme");
    local.artifacts.push_back({"file://" + secret.string(), "secret.txt", "", "", false});
    alfs::runner::BuildOptions strict;
    strict.download_retries = 0;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = true;
    try
    {
        succeeded = run_plan_with_options(test_root / "file-scheme", make_plan(local), strict);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    require(!succeeded, "A file:// source must not be downloaded by default");
    require(read_text(test_root / "file-scheme" / "logs" / "packages" / "test-file-scheme.log")
                    .find("not an http://, https://, or ftp:// URL") != std::string::npos,
            "The package log should say why the file:// source was refused");
    require(!fs::exists(test_root / "file-scheme" / "rootfs" / "sources" / "secret.txt"),
            "The refused file must not reach the sources directory");

    ScriptedHttpServer server(
        {{.status = "302 Found", .headers = "Location: file://" + secret.string() + "\r\n"}});
    auto redirected = make_host_package("test:file-redirect");
    redirected.artifacts.push_back(
        {server.url("/redirect/secret.txt"), "secret.txt", "", "", false});
    std::string output;
    require(!run_quiet(test_root / "file-redirect", redirected, {}, output),
            "A redirect to file:// must fail even when file:// sources are allowed");
    server.join_and_rethrow();
    require(!fs::exists(test_root / "file-redirect" / "rootfs" / "sources" / "secret.txt"),
            "A redirect must not copy a local file into the sources directory");
}

/// @brief Checks the warning about a downloaded source no checksum verified.
///
/// @details The BLFS patches, Python modules, and `certdata.txt` record no
/// checksum and are accepted when not empty; the build must say so, and name
/// a plain-HTTP URL it came from, also after a redirect. A file with a
/// checksum gives no warning.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If the warning is missing or given for a verified file.
void test_unverified_source_warning(const fs::path &test_root)
{
    using alfs::runner::unverified_source_warning;
    const alfs::core::SourceArtifact checked{
        .url = "", .filename = "a", .hash_algo = "md5", .checksum = "00", .is_patch = false};
    const alfs::core::SourceArtifact unchecked{
        .url = "", .filename = "a", .hash_algo = "", .checksum = "", .is_patch = false};
    require(unverified_source_warning("a", {&unchecked, &checked}, "http://example.org/a").empty(),
            "A checksum of any artifact of the file verifies it, whatever the transport");
    const std::string secure =
        unverified_source_warning("a", {&unchecked}, "https://example.org/a");
    require(secure.find("No checksum is recorded for a") != std::string::npos &&
                secure.find("unencrypted") == std::string::npos,
            "A file without checksum is reported; HTTPS is not called unencrypted");
    require(unverified_source_warning("a", {&unchecked}, "ftp://example.org/a")
                    .find("it came unencrypted from ftp://example.org/a") != std::string::npos,
            "FTP is named as unencrypted");

    ScriptedHttpServer server({{.status = "302 Found", .headers = "Location: /plain/notes.txt\r\n"},
                               {.body = "notes\n"},
                               {.body = "verified\n"}});
    auto unverified = make_host_package("test:unverified");
    unverified.artifacts.push_back({server.url("/redirect/notes.txt"), "notes.txt", "", "", false});
    std::string errors;
    require(run_capturing_errors(test_root / "unverified", unverified, errors),
            "A non-empty source without checksum is still accepted");
    require(errors.find("[WARN] No checksum is recorded for notes.txt") != std::string::npos &&
                errors.find("it came unencrypted from " + server.url("/plain/notes.txt")) !=
                    std::string::npos,
            "The build should warn about the unverified file and the plain-HTTP URL it came from");

    auto verified = make_host_package("test:verified");
    verified.artifacts.push_back(
        {server.url("/verified.txt"), "verified.txt", "sha256",
         "672eb8316fec83f94119a4193f9fc552513d56a147502f8be4830e017d817831", false});
    require(run_capturing_errors(test_root / "verified", verified, errors),
            "A file matching its checksum is accepted");
    require(errors.find("No checksum") == std::string::npos,
            "A file with a checksum gives no warning");
    server.join_and_rethrow();
}

/// @brief Checks the archive signatures and HTML detection of downloaded files.
///
/// @param directory Scratch directory for the fixture files.
/// @throws std::runtime_error If an assertion fails.
void test_download_content_rules(const fs::path &directory)
{
    using alfs::runner::DownloadContentVerdict;
    using namespace std::string_literals;
    fs::create_directories(directory);
    const auto verdict =
        [&](const std::string &bytes, const std::string &name, std::string_view content_type = {})
    {
        std::ofstream(directory / "body", std::ios::binary) << bytes;
        return alfs::runner::check_downloaded_content(directory / "body", name, content_type)
            .verdict;
    };
    std::string tar_header(512, '\0');
    tar_header.replace(257, 6, "ustar\0"s);
    require(verdict("\xFD\x37\x7A\x58\x5A\x00rest"s, "a.tar.xz") == DownloadContentVerdict::Ok &&
                verdict("\x1F\x8B\x08rest", "a.tgz") == DownloadContentVerdict::Ok &&
                verdict("BZh91AY", "a.tar.bz2") == DownloadContentVerdict::Ok &&
                verdict("\x28\xB5\x2F\xFDrest", "a.tar.zst") == DownloadContentVerdict::Ok &&
                verdict("PK\x03\x04rest", "a.ZIP") == DownloadContentVerdict::Ok &&
                verdict(tar_header, "a.tar") == DownloadContentVerdict::Ok,
            "Every known archive signature should be accepted for an archive name");
    require(verdict("LZIP\x01rest", "ed-1.20.2.tar.lz") == DownloadContentVerdict::Ok &&
                verdict("\xFD\x37\x7A\x58\x5A\x00rest"s, "pkg-1.0.txz") ==
                    DownloadContentVerdict::Ok &&
                verdict("Not Found\n", "ed-1.20.2.tar.lz") == DownloadContentVerdict::NotArchive &&
                verdict("Not Found\n", "pkg-1.0.txz") == DownloadContentVerdict::NotArchive &&
                verdict("Not Found\n", "PKG-1.0.TAR.XZ") == DownloadContentVerdict::NotArchive,
            "A .tar.lz, a .txz, and an upper-case name, which the build extracts, should need an "
            "archive signature too");
    require(verdict("Not Found\n", "a.tar.xz") == DownloadContentVerdict::NotArchive &&
                verdict("\x1F", "a.tar.gz") == DownloadContentVerdict::NotArchive,
            "An archive name without an archive signature should be rejected");
    require(verdict("\xEF\xBB\xBF <?xml version=\"1.0\"?>\n<!-- x -->\n<HTML>", "a.tar.gz") ==
                DownloadContentVerdict::Html,
            "An HTML page behind a BOM, XML declaration, and comment should be named as such");
    require(verdict("diff -Naur a b\n", "fix.patch", "text/plain") == DownloadContentVerdict::Ok &&
                verdict("diff -Naur a b\n", "fix.patch", "Text/HTML; charset=utf-8") ==
                    DownloadContentVerdict::Html &&
                verdict("<?xml version=\"1.0\"?><!DOCTYPE html>", "fix.patch") ==
                    DownloadContentVerdict::Html &&
                verdict("<html></html>", "manual.html", "text/html") ==
                    DownloadContentVerdict::Ok &&
                verdict("<htmlish", "notes.txt", "text/htmlx") == DownloadContentVerdict::Ok,
            "A non-archive should be rejected only for an HTML type or an HTML start");
}

/// @brief Checks that a mirror's non-archive or HTML body falls back to upstream.
///
/// @param test_root Scratch directory.
/// @throws std::runtime_error If an assertion fails.
void test_rejected_download_content(const fs::path &test_root)
{
    test_download_content_rules(test_root / "content-rules");
    const fs::path fixtures = test_root / "content-fixtures";
    fs::create_directories(fixtures / "mirror");
    fs::create_directories(fixtures / "upstream");
    create_source_archive(fixtures / "upstream", "content-source", "content-source.tar.gz", "-czf");
    std::ofstream(fixtures / "mirror" / "content-source.tar.gz") << "Not Found\n";
    std::ofstream(fixtures / "upstream" / "fix.patch") << "--- a\n+++ b\n";
    std::ofstream(fixtures / "mirror" / "fix.patch")
        << "<?xml version=\"1.0\"?>\n<!-- mirror -->\n<html><body>moved</body></html>\n";

    auto package = make_host_package("test:content-check");
    const std::string upstream = "file://" + (fixtures / "upstream").string() + "/";
    package.artifacts.push_back(
        {upstream + "content-source.tar.gz", "content-source.tar.gz", "", "", false});
    package.artifacts.push_back({upstream + "fix.patch", "fix.patch", "", "", false});
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"test -f README && grep -q '+++ b' \"$LFS/sources/fix.patch\""},
                             false});
    alfs::runner::BuildOptions mirrored;
    mirrored.allow_file_urls = true; // local fixtures
    mirrored.mirrors.emplace(upstream, "file://" + (fixtures / "mirror").string() + "/");
    std::string output;
    require(run_quiet(test_root / "content-mirror", package, mirrored, output),
            "A mirror body that fails the content check should fall back to upstream");
    require(output.find("Unable to download content-source.tar.gz: the download is not an "
                        "archive") != std::string::npos &&
                output.find("Unable to download fix.patch: server sent an HTML page") !=
                    std::string::npos,
            "The rejected mirror bodies should be reported before the fallback");
}
} // namespace

/// @brief Verifies how the build downloads, verifies, and caches package sources.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a check fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-source-downloads");
    cases.run("checksums_and_download_output",
              [&] { test_checksums_and_download_output(temp_root); });
    cases.run("html_challenge_retry", [&] { test_html_challenge_retry(temp_root); });
    cases.run("parallel_downloads", [&] { test_parallel_downloads(temp_root); });
    cases.run("sources_fetched_when_needed", [&] { test_sources_fetched_when_needed(temp_root); });
    cases.run("persistent_cache", [&] { test_persistent_cache(temp_root); });
    cases.run("missing_download", [&] { test_missing_download(temp_root); });
    cases.run("corrupt_checksum", [&] { test_corrupt_checksum(temp_root); });
    cases.run("zero_byte_sources", [&] { test_zero_byte_sources(temp_root); });
    cases.run("mirror_redirect_retries", [&] { test_mirror_redirect_retries(temp_root); });
    cases.run("download_schemes", [&] { test_download_schemes(temp_root); });
    cases.run("unverified_source_warning", [&] { test_unverified_source_warning(temp_root); });
    cases.run("rejected_download_content", [&] { test_rejected_download_content(temp_root); });

    fs::remove_all(temp_root);
    return cases.finish();
}
