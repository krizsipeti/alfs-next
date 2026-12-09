#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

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
            const auto stamp =
                std::chrono::steady_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() /
                   ("alfs-next-test-prefetch-" + std::to_string(stamp));
            fs::create_directories(path);
        }

        /// @brief Removes the temporary directory and every file below it.
        ///
        /// @return None.
        /// @throws None.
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

    /// @brief Throws when a test condition does not hold.
    ///
    /// @param condition Condition that must be true.
    /// @param message Failure description echoed through the exception.
    /// @return None.
    /// @throws std::runtime_error If the condition is false.
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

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
        return std::string(std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>());
    }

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
        int out_pipe[2];
        int err_pipe[2];
        if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0)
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
            char buffer[4096];
            ssize_t count = 0;
            while ((count = read(fd, buffer, sizeof(buffer))) > 0)
                output.append(buffer, static_cast<std::size_t>(count));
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
        require(longest.size() == 2,
                "A matching mirror must produce a mirror-first candidate pair");
        require(longest.front() == "https://fast.example.net/software/bash.tar.xz",
                "The longest matching mirror prefix must win");
        require(longest.back() == "https://gnu.org/software/bash.tar.xz",
                "The upstream URL must remain available as the last fallback");

        const auto shorter =
            alfs::runner::resolve_artifact_urls("https://gnu.org/gcc.tar.xz", mirrors);
        require(shorter.size() == 2 && shorter.front() ==
                                           "https://mirror.example.org/gnu/gcc.tar.xz",
                "A shorter prefix must still rewrite a non-overlapping URL");

        const auto identity =
            alfs::runner::resolve_artifact_urls("https://kernel.org/pub/linux.tar.xz", mirrors);
        require(identity.size() == 1 &&
                    identity.front() == "https://kernel.org/pub/linux.tar.xz",
                "An unchanged mirror mapping must not add a duplicate candidate");

        const auto passthrough =
            alfs::runner::resolve_artifact_urls("https://unmapped.example/a.tar.gz", mirrors);
        require(passthrough.size() == 1 &&
                    passthrough.front() == "https://unmapped.example/a.tar.gz",
                "Unmapped URLs must pass through unchanged");

        const auto no_mirrors = alfs::runner::resolve_artifact_urls(
            "https://gnu.org/software/bash.tar.xz", {});
        require(no_mirrors.size() == 1 &&
                    no_mirrors.front() == "https://gnu.org/software/bash.tar.xz",
                "An empty mirror table must return the upstream URL only");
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

        require(alfs::runner::artifact_checksum_matches(
                    artifact, cache / "payload.tar.xz"),
                "The cache fixture must match its recorded SHA-256 checksum");

        const alfs::runner::PrefetchSummary summary =
            prefetcher.prefetch_plan(make_plan({artifact}));
        require(summary.total_unique == 1, "One unique artifact must be discovered");
        require(summary.copied_from_cache == 1,
                "A corrupt sources entry must be replaced from the source cache");
        require(summary.failed == 0 && summary.failed_artifacts.empty(),
                "Offline cache restoration must not report failures");
        require(read_file(sources / "payload.tar.xz") == "prefetch payload",
                "The corrupt sources file must be overwritten by the cached payload");
        require(alfs::runner::artifact_checksum_matches(
                    artifact, sources / "payload.tar.xz"),
                "The restored file must pass checksum verification");

        const alfs::runner::PrefetchSummary second =
            prefetcher.prefetch_plan(make_plan({artifact}));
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
            {"prefetch", "-p", plan_dir.string(), "--sources", sources.string(),
             "--verify-only"});
        require(cli.exit_code == 1,
                "alfs-builder prefetch --verify-only must exit with status 1 on failure");
        require(cli.stdout_text.find("[PREFETCH] Total: 1") != std::string::npos,
                "The prefetch summary must report the total artifact count");
        require(cli.stdout_text.find("Failed: 1") != std::string::npos,
                "The prefetch summary must report the failure count");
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
        require(!leftover_partial,
                "Rejected downloads must not leave partial files behind");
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
        for (const std::string &name :
             std::vector<std::string>{"../escape.txt", "sub/dir.txt"})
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
        const alfs::runner::PrefetchSummary summary =
            prefetcher.prefetch_plan(make_plan(artifacts));
        require(summary.total_unique == 2,
                "Both unsafe filenames must still be counted as unique artifacts");
        require(summary.failed == 2,
                "Path traversal and separator filenames must be rejected");
        require(!fs::exists(root / "escape.txt"),
                "A rejected traversal filename must not write outside sources_dir");
        require(!fs::exists(sources / "sub"),
                "A rejected separator filename must not create nested directories");
    }
} // namespace

/// @brief Verifies URL mirroring, offline cache recovery, and prefetch failure reporting.
///
/// @return Zero when every prefetch scenario passes.
/// @throws std::runtime_error If a fixture, plan, or CLI invocation fails unexpectedly.
int main()
{
    const TemporaryDirectory temporary;
    const fs::path &root = temporary.path;

    test_resolve_artifact_urls();
    test_cache_repair(root / "cache-repair");
    test_verify_only_missing(root / "verify-only");
    test_reject_non_http_url(root / "non-http");
    test_reject_unsafe_filename(root / "unsafe-name");

    std::cout << "Source prefetcher test passed!\n";
    return 0;
}
