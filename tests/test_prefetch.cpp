#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

namespace fs = std::filesystem;

/// @brief Payload bytes of the source artifact fixture used by the same tests.
constexpr std::string_view kPayload = "prefetch payload";

/// @brief Digest of the `"prefetch payload"` fixture used by the offline tests.
constexpr std::string_view kPayloadSha256 =
    "cbdd7d1d9cd1950cf13c1917521d5e0707224535069033a60df2df525fc88e0d";

/// @brief RAII guard for a unique temporary test directory.
struct TemporaryDirectory
{
    fs::path path;

    /// @brief Creates a unique directory below the system temporary directory.
    ///
    /// @throws std::filesystem::filesystem_error If the directory cannot be created.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-test-prefetch");
        fs::create_directories(path);
    }

    /// @brief Removes the temporary directory and every file below it.
    ///
    /// @return None.
    /// @throws None.
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

/// @brief Result of running the CLI in a child process.
struct CliResult
{
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
};

/// @brief Writes exact bytes to a file, creating parent directories.
///
/// @param path Destination file path.
/// @param content Bytes to write verbatim.
/// @return None.
/// @throws std::runtime_error If the file cannot be opened or written.
void write_file(const fs::path &path, std::string_view content)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to open " + path.string() + " for writing.");
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output)
        throw std::runtime_error("Unable to write " + path.string() + ".");
}

/// @brief Reads the entire contents of a file.
///
/// @param path Source file path.
/// @return File contents as a string.
/// @throws std::runtime_error If the file cannot be opened.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read " + path.string() + ".");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Serves exactly one scripted HTTP response over a loopback listener.
///
/// The fixture binds `127.0.0.1` on an ephemeral port, answers the single
/// request the prefetcher issues, and records the request line and target so
/// the test can assert which candidate URL was actually contacted. No external
/// network interface is used and no DNS lookup is performed.
class SingleResponseHttpServer
{
public:
    /// @brief Opens an ephemeral loopback port and starts the single-response worker.
    ///
    /// @param status_line Complete HTTP status line, for example `HTTP/1.1 200 OK`.
    /// @param body Response body bytes, sent verbatim after the headers.
    /// @throws std::runtime_error If the listener cannot be created, bound, or inspected.
    SingleResponseHttpServer(std::string status_line, std::string body)
        : status_line_(std::move(status_line))
        , body_(std::move(body))
        , listener_(socket(AF_INET, SOCK_STREAM, 0))
    {

        if (listener_ < 0)
            throw std::runtime_error("Unable to create the test HTTP listener.");

        try
        {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            if (bind(listener_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
            {
                throw std::runtime_error("Unable to bind the test HTTP listener.");
            }
            if (listen(listener_, 1) < 0)
                throw std::runtime_error("Unable to listen on the test HTTP port.");

            socklen_t address_length = sizeof(address);
            if (getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &address_length) < 0)
            {
                throw std::runtime_error("Unable to inspect the test HTTP port.");
            }
            port_ = ntohs(address.sin_port);
            worker_ = std::thread([this] { serve(); });
        }
        catch (...)
        {
            close(listener_);
            listener_ = -1;
            throw;
        }
    }

    /// @brief Stops the listener and joins its worker thread.
    ///
    /// @throws None.
    ~SingleResponseHttpServer()
    {
        if (worker_.joinable())
        {
            shutdown(listener_, SHUT_RDWR);
            worker_.join();
        }
        if (listener_ >= 0)
            close(listener_);
    }

    SingleResponseHttpServer(const SingleResponseHttpServer &) = delete;
    SingleResponseHttpServer &operator=(const SingleResponseHttpServer &) = delete;
    SingleResponseHttpServer(SingleResponseHttpServer &&) = delete;
    SingleResponseHttpServer &operator=(SingleResponseHttpServer &&) = delete;

    /// @brief Returns the loopback base URL of this fixture without a trailing slash.
    ///
    /// @return `http://127.0.0.1:<port>` for the fixture's ephemeral port.
    /// @throws None.
    [[nodiscard]] std::string base_url() const
    {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    /// @brief Returns the request target observed by the server.
    ///
    /// @return Request target such as `/mirror/sample.txt`, empty before a request.
    /// @throws None.
    [[nodiscard]] std::string request_target() const { return request_target_; }

    /// @brief Waits for the scripted request and rethrows any server-side failure.
    ///
    /// @throws std::runtime_error If the request was never served or a transfer failed.
    void join_and_rethrow()
    {
        if (worker_.joinable())
            worker_.join();
        if (server_error_)
            std::rethrow_exception(server_error_);
        if (request_target_.empty())
            throw std::runtime_error("The test HTTP server received no request.");
    }

private:
    /// @brief Accepts one request, records its target, and writes the scripted response.
    ///
    /// @return None.
    /// @throws std::runtime_error If reading the request or sending the response fails.
    void serve()
    {
        try
        {
            pollfd listener_poll{.fd = listener_, .events = POLLIN, .revents = 0};
            const int ready = poll(&listener_poll, 1, 15000);
            if (ready <= 0 || (listener_poll.revents & POLLIN) == 0)
                throw std::runtime_error("Timed out waiting for a test HTTP request.");

            const int client = accept(listener_, nullptr, nullptr);
            if (client < 0)
                throw std::runtime_error("Unable to accept a test HTTP request.");
            try
            {
                const std::string request = read_request(client);
                const std::size_t line_end = request.find("\r\n");
                const std::size_t first_space = request.find(' ');
                const std::size_t second_space = first_space == std::string::npos
                                                     ? std::string::npos
                                                     : request.find(' ', first_space + 1);
                if (line_end == std::string::npos || first_space == std::string::npos ||
                    second_space == std::string::npos || second_space > line_end)
                {
                    throw std::runtime_error("The test HTTP request line is malformed.");
                }
                request_target_ = request.substr(first_space + 1, second_space - first_space - 1);

                const std::string headers = status_line_ + "\r\n" +
                                            "Content-Type: application/octet-stream\r\n"
                                            "Content-Length: " +
                                            std::to_string(body_.size()) +
                                            "\r\n"
                                            "Connection: close\r\n\r\n";
                send_all(client, headers);
                send_all(client, body_);
            }
            catch (...)
            {
                close(client);
                throw;
            }
            close(client);
        }
        catch (...)
        {
            server_error_ = std::current_exception();
        }
    }

    /// @brief Reads request headers from a connected client socket.
    ///
    /// @param client Accepted client socket.
    /// @return Raw request text up to and including the blank line.
    /// @throws std::runtime_error If the client disconnects or headers exceed 16 KiB.
    static std::string read_request(int client)
    {
        std::string request;
        std::array<char, 4096> buffer{};
        while (request.find("\r\n\r\n") == std::string::npos)
        {
            if (request.size() >= 16384)
                throw std::runtime_error("Test HTTP request headers are too large.");
            const ssize_t received = recv(client, buffer.data(), buffer.size(), 0);
            if (received <= 0)
                throw std::runtime_error("Unable to read a test HTTP request.");
            request.append(buffer.data(), static_cast<std::size_t>(received));
        }
        return request;
    }

    /// @brief Writes an entire buffer to a connected client socket.
    ///
    /// @param client Accepted client socket.
    /// @param data Bytes to transmit.
    /// @throws std::runtime_error If the socket rejects the transfer.
    static void send_all(int client, std::string_view data)
    {
        std::size_t sent = 0;
        while (sent < data.size())
        {
            const ssize_t count =
                send(client, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (count <= 0)
                throw std::runtime_error("Unable to send a test HTTP response.");
            sent += static_cast<std::size_t>(count);
        }
    }

    std::string status_line_;
    std::string body_;
    int listener_ = -1;
    unsigned short port_ = 0;
    std::thread worker_;
    std::string request_target_;
    std::exception_ptr server_error_;
};

/// @brief Builds a one-node plan that references the supplied artifacts.
///
/// @param artifacts Source artifacts recorded for the single package node.
/// @return A plan whose execution order contains exactly one node.
/// @throws None.
alfs::core::BuildPlan make_plan(std::vector<alfs::core::SourceArtifact> artifacts)
{
    alfs::core::PackageNode node;
    node.node_id = "test:prefetch";
    node.name = "Prefetch Fixture";
    node.context = alfs::core::ExecContext::HostCrossUser;
    node.artifacts = std::move(artifacts);

    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\ntrue\n";
    plan.execution_order.push_back(node.node_id);
    plan.nodes.emplace(node.node_id, std::move(node));
    return plan;
}

/// @brief Executes ALFS_BUILDER_PATH and captures stdout, stderr, and the exit code.
///
/// @param args Command-line arguments excluding `argv[0]`.
/// @return Captured exit status and output streams.
/// @throws std::runtime_error If `pipe`, `fork`, or `waitpid` fails.
CliResult run_cli(const std::vector<std::string> &args)
{
    std::array<int, 2> out_pipe{};
    std::array<int, 2> err_pipe{};
    if (pipe(out_pipe.data()) != 0 || pipe(err_pipe.data()) != 0)
        throw std::runtime_error("pipe() failed in run_cli");

    const pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("fork() failed in run_cli");

    if (pid == 0)
    {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);

        std::string binary = ALFS_BUILDER_PATH;
        std::vector<std::string> mutable_args = args;
        std::vector<char *> argv;
        argv.reserve(mutable_args.size() + 2);
        argv.push_back(binary.data());
        for (std::string &argument : mutable_args)
            argv.push_back(argument.data());
        argv.push_back(nullptr);

        execv(binary.c_str(), argv.data());
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);

    auto read_all = [](int fd)
    {
        std::string output;
        std::array<char, 4096> buffer{};
        ssize_t count = 0;
        while ((count = read(fd, buffer.data(), buffer.size())) > 0)
            output.append(buffer.data(), static_cast<std::size_t>(count));
        close(fd);
        return output;
    };

    CliResult result;
    result.stdout_text = read_all(out_pipe[0]);
    result.stderr_text = read_all(err_pipe[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        throw std::runtime_error("waitpid() failed in run_cli");
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
}

/// @brief Verifies longest-prefix mirror selection and upstream fallback ordering.
///
/// @return None.
/// @throws std::runtime_error If a candidate list has an unexpected shape.
void test_resolve_artifact_urls()
{
    const std::map<std::string, std::string> mirrors = {
        {"https://gnu.org", "https://mirror.example.org/gnu"},
        {"https://gnu.org/software/", "https://fast.example.net/software/"},
        {"https://kernel.org", "https://kernel.org"}};

    const auto longest =
        alfs::runner::resolve_artifact_urls("https://gnu.org/software/bash.tar.xz", mirrors);
    require(longest.size() == 2, "A matching mirror must produce a mirror-first candidate pair");
    require(longest.front() == "https://fast.example.net/software/bash.tar.xz",
            "The longest matching mirror prefix must win");
    require(longest.back() == "https://gnu.org/software/bash.tar.xz",
            "The upstream URL must remain available as the last fallback");

    const auto shorter = alfs::runner::resolve_artifact_urls("https://gnu.org/gcc.tar.xz", mirrors);
    require(shorter.size() == 2 && shorter.front() == "https://mirror.example.org/gnu/gcc.tar.xz",
            "A shorter prefix must still rewrite a non-overlapping URL");

    const auto identity =
        alfs::runner::resolve_artifact_urls("https://kernel.org/pub/linux.tar.xz", mirrors);
    require(identity.size() == 1 && identity.front() == "https://kernel.org/pub/linux.tar.xz",
            "An unchanged mirror mapping must not add a duplicate candidate");

    const auto passthrough =
        alfs::runner::resolve_artifact_urls("https://unmapped.example/a.tar.gz", mirrors);
    require(passthrough.size() == 1 && passthrough.front() == "https://unmapped.example/a.tar.gz",
            "Unmapped URLs must pass through unchanged");

    const auto no_mirrors =
        alfs::runner::resolve_artifact_urls("https://gnu.org/software/bash.tar.xz", {});
    require(no_mirrors.size() == 1 && no_mirrors.front() == "https://gnu.org/software/bash.tar.xz",
            "An empty mirror table must return the upstream URL only");

    const auto redirector =
        alfs::runner::resolve_artifact_urls("https://ftpmirror.gnu.org/m4/m4-1.4.21.tar.xz", {});
    require(redirector.size() == 2 &&
                redirector.front() == "https://ftpmirror.gnu.org/m4/m4-1.4.21.tar.xz" &&
                redirector.back() == "https://ftp.gnu.org/gnu/m4/m4-1.4.21.tar.xz",
            "A GNU redirector URL must fall back to the GNU master server last");
}

/// @brief Verifies offline cache restoration replaces a corrupt sources entry.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If the corrupt file is not repaired from the cache.
void test_cache_repair(const fs::path &root)
{
    const fs::path sources = root / "sources";
    const fs::path cache = root / "cache";
    std::filesystem::create_directories(sources);
    std::filesystem::create_directories(cache);

    write_file(cache / "payload.tar.xz", "prefetch payload");
    write_file(sources / "payload.tar.xz", "corrupt payload");

    alfs::core::SourceArtifact artifact;
    artifact.url = "https://example.invalid/payload.tar.xz";
    artifact.filename = "payload.tar.xz";
    artifact.hash_algo = "sha256";
    artifact.checksum = kPayloadSha256;

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.source_cache_dir = cache;
    options.verify_only = true;
    options.quiet = true;
    const alfs::runner::SourcePrefetcher prefetcher(options);

    require(alfs::runner::artifact_checksum_matches(artifact, cache / "payload.tar.xz"),
            "The cache fixture must match its recorded SHA-256 checksum");

    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(make_plan({artifact}));
    require(summary.total_unique == 1, "One unique artifact must be discovered");
    require(summary.copied_from_cache == 1,
            "A corrupt sources entry must be replaced from the source cache");
    require(summary.failed == 0 && summary.failed_artifacts.empty(),
            "Offline cache restoration must not report failures");
    require(read_file(sources / "payload.tar.xz") == "prefetch payload",
            "The corrupt sources file must be overwritten by the cached payload");
    require(alfs::runner::artifact_checksum_matches(artifact, sources / "payload.tar.xz"),
            "The restored file must pass checksum verification");

    const alfs::runner::PrefetchSummary second = prefetcher.prefetch_plan(make_plan({artifact}));
    require(second.already_valid == 1 && second.copied_from_cache == 0,
            "A second run must recognize the verified local artifact");
}

/// @brief Verifies that a missing artifact fails in verify-only mode and through the CLI.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If the failure is not reported or the CLI exits with zero.
void test_verify_only_missing(const fs::path &root)
{
    const fs::path sources = root / "sources";
    const fs::path plan_dir = root / "planetree";
    std::filesystem::create_directories(sources);

    alfs::core::SourceArtifact artifact;
    artifact.url = "https://example.invalid/absent.tar.xz";
    artifact.filename = "absent.tar.xz";
    artifact.hash_algo = "sha256";
    artifact.checksum = kPayloadSha256;
    const alfs::core::BuildPlan plan = make_plan({artifact});
    alfs::core::save_build_plan(plan, plan_dir);

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.verify_only = true;
    options.quiet = true;
    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(plan);
    require(summary.failed == 1,
            "A missing artifact must be counted as one failure under --verify-only");
    require(summary.failed_artifacts.size() == 1 &&
                summary.failed_artifacts.front() == "absent.tar.xz",
            "The failed artifact filename must be reported");
    require(!fs::exists(sources / "absent.tar.xz"),
            "Verify-only mode must not create the missing artifact");

    const CliResult cli = run_cli(
        {"prefetch", "-p", plan_dir.string(), "--sources", sources.string(), "--verify-only"});
    require(cli.exit_code == 1,
            "alfs-builder prefetch --verify-only must exit with status 1 on failure");
    require(cli.stdout_text.find("[PREFETCH] Total: 1") != std::string::npos,
            "The prefetch summary must report the total artifact count");
    require(cli.stdout_text.find("Failed: 1") != std::string::npos,
            "The prefetch summary must report the failure count");
}

/// @brief Verifies `prefetch --rootfs`, `--source-cache-dir`, and the deprecated `--cache-dir`.
///
/// @details Without `--sources` the artifacts go to `<rootfs>/sources`, as in
/// `build`; the old `--cache-dir` still names the prefetched source cache, with
/// a warning, and `--rootfs` cannot be combined with `--sources`.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If a run stages the artifact elsewhere or exits wrongly.
void test_cli_rootfs_and_cache_options(const fs::path &root)
{
    const fs::path cache = root / "cache";
    const fs::path plan_dir = root / "plan";
    std::filesystem::create_directories(cache);
    write_file(cache / "payload.tar.xz", "prefetch payload");
    alfs::core::SourceArtifact artifact;
    artifact.url = "https://example.invalid/payload.tar.xz";
    artifact.filename = "payload.tar.xz";
    artifact.hash_algo = "sha256";
    artifact.checksum = kPayloadSha256;
    alfs::core::save_build_plan(make_plan({artifact}), plan_dir);

    const fs::path rootfs = root / "rootfs";
    const CliResult staged =
        run_cli({"prefetch", "-p", plan_dir.string(), "--rootfs", rootfs.string(),
                 "--source-cache-dir", cache.string(), "--verify-only"});
    require(staged.exit_code == 0 && staged.stdout_text.find("Cache: 1") != std::string::npos,
            "prefetch --source-cache-dir must restore the artifact from the cache");
    require(read_file(rootfs / "sources" / "payload.tar.xz") == "prefetch payload",
            "prefetch --rootfs must stage the artifact in <rootfs>/sources");

    const fs::path old_rootfs = root / "old-rootfs";
    const CliResult alias =
        run_cli({"prefetch", "-p", plan_dir.string(), "--rootfs", old_rootfs.string(),
                 "--cache-dir", cache.string(), "--verify-only"});
    require(alias.exit_code == 0 && fs::exists(old_rootfs / "sources" / "payload.tar.xz"),
            "The deprecated prefetch --cache-dir must still name the source cache");
    require(alias.stderr_text.find("--cache-dir is deprecated") != std::string::npos,
            "The deprecated prefetch --cache-dir must warn");

    const CliResult both =
        run_cli({"prefetch", "-p", plan_dir.string(), "--rootfs", rootfs.string(), "--sources",
                 (root / "other").string(), "--verify-only"});
    require(both.exit_code != 0 && !fs::exists(root / "other"),
            "prefetch --rootfs and --sources must exclude each other");
    const CliResult twice =
        run_cli({"prefetch", "-p", plan_dir.string(), "--cache-dir", cache.string(),
                 "--source-cache-dir", cache.string(), "--verify-only"});
    require(twice.exit_code != 0, "--cache-dir and --source-cache-dir must exclude each other");
}

/// @brief Verifies that non-HTTP(S) URLs are rejected before any transfer.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If a `file://` artifact is accepted.
void test_reject_non_http_url(const fs::path &root)
{
    const fs::path sources = root / "sources";
    const fs::path fixture = root / "file-source.txt";
    std::filesystem::create_directories(sources);
    write_file(fixture, "prefetch payload");

    alfs::core::SourceArtifact artifact;
    artifact.url = "file://" + fixture.string();
    artifact.filename = "file-source.txt";
    artifact.hash_algo = "sha256";
    artifact.checksum = kPayloadSha256;

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.quiet = true;

    // Run the rejection in a child process whose PATH lacks curl: a spawn would
    // fail and turn this scenario into an ambiguous "download failed" result.
    const pid_t child = fork();
    require(child >= 0, "fork() failed while isolating the file:// rejection case");
    if (child == 0)
    {
        (void)setenv("PATH", "/nonexistent", 1);
        const alfs::runner::SourcePrefetcher isolated_prefetcher(options);
        const bool accepted = isolated_prefetcher.fetch_single_artifact(artifact);
        _exit(accepted ? 0 : 1);
    }
    int status = 0;
    require(waitpid(child, &status, 0) == child,
            "waitpid() failed while isolating the file:// rejection case");
    require(WIFEXITED(status) && WEXITSTATUS(status) == 1,
            "A file:// URL must be rejected instead of requiring a curl transfer");

    const alfs::runner::SourcePrefetcher prefetcher(options);
    require(!prefetcher.fetch_single_artifact(artifact),
            "A file:// URL must be rejected instead of copied from disk");
    require(!fs::exists(sources / "file-source.txt"),
            "Rejected file:// URLs must not create a sources entry");

    bool leftover_partial = false;
    for (const fs::directory_entry &entry : fs::directory_iterator(sources))
    {
        if (entry.path().filename().string().find(".part") != std::string::npos)
            leftover_partial = true;
    }
    require(!leftover_partial, "Rejected downloads must not leave partial files behind");
}

/// @brief Verifies that path-traversal artifact names are rejected and counted.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If an unsafe filename is staged outside sources_dir.
void test_reject_unsafe_filename(const fs::path &root)
{
    const fs::path sources = root / "sources";
    std::filesystem::create_directories(sources);

    std::vector<alfs::core::SourceArtifact> artifacts;
    for (const std::string &name : std::vector<std::string>{"../escape.txt", "sub/dir.txt"})
    {
        alfs::core::SourceArtifact artifact;
        artifact.url = "https://example.invalid/" + name;
        artifact.filename = name;
        artifacts.push_back(artifact);
    }

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.verify_only = true;
    options.quiet = true;
    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(make_plan(artifacts));
    require(summary.total_unique == 2,
            "Both unsafe filenames must still be counted as unique artifacts");
    require(summary.failed == 2, "Path traversal and separator filenames must be rejected");
    require(!fs::exists(root / "escape.txt"),
            "A rejected traversal filename must not write outside sources_dir");
    require(!fs::exists(sources / "sub"),
            "A rejected separator filename must not create nested directories");
}
/// @brief Verifies that a configured mirror prefix is used for a live download.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If the mirror is bypassed or the payload is not staged.
void test_mirror_download(const fs::path &root)
{
    const fs::path sources = root / "sources";
    fs::create_directories(sources);

    SingleResponseHttpServer mirror("HTTP/1.1 200 OK", std::string(kPayload));

    // The upstream host name never resolves; only the mirror can supply the file.
    alfs::core::SourceArtifact artifact;
    artifact.url = "https://upstream.invalid/pub/sample.txt";
    artifact.filename = "sample.txt";
    artifact.hash_algo = "sha256";
    artifact.checksum = kPayloadSha256;

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.mirrors.emplace("https://upstream.invalid/pub/", mirror.base_url() + "/mirror/");
    options.parallel_jobs = 1;
    options.quiet = true;
    options.download_retries = 0; // each fixture answers one request

    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(make_plan({artifact}));
    mirror.join_and_rethrow();

    require(summary.downloaded == 1,
            "A mirror download must be counted as one downloaded artifact");
    require(summary.failed == 0, "A mirror that serves the valid payload must not fail");
    require(mirror.request_target() == "/mirror/sample.txt",
            "The prefetcher must request the mirrored path, not the upstream URL");
    require(read_file(sources / "sample.txt") == std::string(kPayload),
            "The mirrored payload must be staged verbatim in sources_dir");
}

/// @brief Verifies that a broken mirror falls back to the upstream URL.
///
/// Covers both failure modes the prefetcher must absorb: an HTTP error status
/// from the mirror and a mirror payload whose SHA-256 digest does not match the
/// plan entry. In each case the upstream copy must win.
///
/// @param root Isolated test directory for this scenario.
/// @return None.
/// @throws std::runtime_error If the fallback does not consult the upstream URL.
void test_mirror_fallback(const fs::path &root)
{
    /// @brief One mirror failure mode exercised by the fallback test.
    struct Scenario
    {
        std::string name;
        std::string mirror_status_line;
        std::string mirror_body;
        bool with_checksum = true;
    };

    // An empty 200 body must be refused even for an artifact without a checksum.
    const std::vector<Scenario> scenarios = {
        {.name = "http-404", .mirror_status_line = "HTTP/1.1 404 Not Found", .mirror_body = ""},
        {.name = "checksum-mismatch",
         .mirror_status_line = "HTTP/1.1 200 OK",
         .mirror_body = "corrupted mirror payload"},
        {.name = "empty-body",
         .mirror_status_line = "HTTP/1.1 200 OK",
         .mirror_body = "",
         .with_checksum = false}};

    for (const Scenario &scenario : scenarios)
    {
        const fs::path case_root = root / scenario.name;
        const fs::path sources = case_root / "sources";
        fs::create_directories(sources);

        SingleResponseHttpServer mirror(scenario.mirror_status_line, scenario.mirror_body);
        SingleResponseHttpServer upstream("HTTP/1.1 200 OK", std::string(kPayload));

        alfs::core::SourceArtifact artifact;
        artifact.url = upstream.base_url() + "/pub/sample.txt";
        artifact.filename = "sample.txt";
        if (scenario.with_checksum)
        {
            artifact.hash_algo = "sha256";
            artifact.checksum = kPayloadSha256;
        }

        alfs::runner::PrefetchOptions options;
        options.sources_dir = sources;
        options.mirrors.emplace(upstream.base_url() + "/pub/", mirror.base_url() + "/mirror/");
        options.parallel_jobs = 1;
        options.quiet = true;
        options.download_retries = 0; // each fixture answers one request

        const alfs::runner::SourcePrefetcher prefetcher(options);
        const alfs::runner::PrefetchSummary summary =
            prefetcher.prefetch_plan(make_plan({artifact}));

        mirror.join_and_rethrow();
        upstream.join_and_rethrow();

        require(mirror.request_target() == "/mirror/sample.txt",
                "The prefetcher must try the mirror candidate first");
        require(upstream.request_target() == "/pub/sample.txt",
                "The prefetcher must fall back to the upstream URL");
        require(summary.downloaded == 1,
                "A successful upstream fallback must be counted as downloaded");
        require(summary.failed == 0, "An absorbed mirror failure must not fail the artifact");
        require(read_file(sources / "sample.txt") == std::string(kPayload),
                "The upstream payload must replace the rejected mirror copy");
    }
}
/// @brief Verifies that prefetch applies the build's content check to a download.
///
/// @details A server that answers an archive name with an HTML page (a
/// challenge or landing page) must not leave that page in sources_dir, even
/// for an artifact without a checksum.
///
/// @param root Isolated test directory for this scenario.
/// @throws std::runtime_error If the HTML page is accepted.
void test_reject_html_body(const fs::path &root)
{
    const fs::path sources = root / "sources";
    fs::create_directories(sources);
    SingleResponseHttpServer server("HTTP/1.1 200 OK",
                                    "<!DOCTYPE html><html><body>Please wait</body></html>");

    alfs::core::SourceArtifact artifact;
    artifact.url = server.base_url() + "/pub/page.tar.gz";
    artifact.filename = "page.tar.gz";

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.parallel_jobs = 1;
    options.quiet = true;
    options.download_retries = 0;
    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(make_plan({artifact}));
    server.join_and_rethrow();

    require(summary.failed == 1 && summary.downloaded == 0,
            "An HTML page served for an archive name must fail the artifact");
    require(!fs::exists(sources / "page.tar.gz"),
            "A rejected HTML page must not be placed in sources_dir");
}

/// @brief Verifies that every artifact of a file name counts, not only the first.
///
/// @details Two nodes name the same file; only the second records its checksum.
/// A download that does not match it must fail, as it would in a build.
///
/// @param root Isolated test directory for this scenario.
/// @throws std::runtime_error If the checksum of the second node is ignored.
void test_duplicate_names_keep_checksums(const fs::path &root)
{
    const fs::path sources = root / "sources";
    fs::create_directories(sources);
    SingleResponseHttpServer server("HTTP/1.1 200 OK", "not the payload");

    alfs::core::SourceArtifact first;
    first.url = server.base_url() + "/pub/shared.txt";
    first.filename = "shared.txt";
    alfs::core::SourceArtifact second = first;
    second.hash_algo = "sha256";
    second.checksum = kPayloadSha256;

    alfs::core::BuildPlan plan = make_plan({first});
    alfs::core::PackageNode other = plan.nodes.at("test:prefetch");
    other.node_id = "test:prefetch-other";
    other.artifacts = {second};
    plan.execution_order.push_back(other.node_id);
    plan.nodes.emplace(other.node_id, std::move(other));

    alfs::runner::PrefetchOptions options;
    options.sources_dir = sources;
    options.parallel_jobs = 1;
    options.quiet = true;
    options.download_retries = 0;
    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary = prefetcher.prefetch_plan(plan);
    server.join_and_rethrow();

    require(summary.total_unique == 1, "Both nodes name one file");
    require(summary.failed == 1 && !fs::exists(sources / "shared.txt"),
            "The checksum recorded by the second node must reject the wrong download");
}
} // namespace

/// @brief Verifies mirror-first downloads, upstream fallback, cache recovery, and failures.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a fixture, plan, or CLI invocation fails unexpectedly.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const TemporaryDirectory temporary;
    const fs::path &root = temporary.path;

    cases.run("resolve_artifact_urls", test_resolve_artifact_urls);
    cases.run("cache_repair", [&] { test_cache_repair(root / "cache-repair"); });
    cases.run("verify_only_missing", [&] { test_verify_only_missing(root / "verify-only"); });
    cases.run("cli_rootfs_and_cache_options",
              [&] { test_cli_rootfs_and_cache_options(root / "cli-options"); });
    cases.run("reject_non_http_url", [&] { test_reject_non_http_url(root / "non-http"); });
    cases.run("reject_unsafe_filename", [&] { test_reject_unsafe_filename(root / "unsafe-name"); });
    cases.run("mirror_download", [&] { test_mirror_download(root / "mirror-download"); });
    cases.run("mirror_fallback", [&] { test_mirror_fallback(root / "mirror-fallback"); });
    cases.run("reject_html_body", [&] { test_reject_html_body(root / "html-body"); });
    cases.run("duplicate_names_keep_checksums",
              [&] { test_duplicate_names_keep_checksums(root / "duplicate-names"); });

    return cases.finish();
}
