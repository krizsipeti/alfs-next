#include "alfs/runner/SourcePrefetcher.hpp"
#include "alfs/core/BuildPlan.hpp"
#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <sys/types.h>
#include <sys/wait.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Lowest permitted worker count for a parallel prefetch run.
        constexpr std::size_t kMinParallelJobs = 1;
        /// @brief Highest permitted worker count for a parallel prefetch run.
        constexpr std::size_t kMaxParallelJobs = 16;
        /// @brief Number of seconds curl may spend establishing a connection.
        constexpr long kConnectTimeoutSeconds = 30;
        /// @brief Number of retries curl performs for transient transfer errors.
        constexpr long kDownloadRetries = 2;
        /// @brief Size of the buffer used while hashing file contents.
        constexpr std::size_t kHashBufferSize = 32768;

        /// @brief Result of staging one source artifact into the sources directory.
        enum class ArtifactOutcome
        {
            AlreadyValid,
            CopiedFromCache,
            Downloaded,
            Failed
        };

        /// @brief Converts a string to lowercase using unsigned-character-safe classification.
        ///
        /// @param value String to normalize.
        /// @return Lowercase copy of the input.
        /// @throws None.
        std::string lowercase(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::tolower(ch)); });
            return value;
        }

        /// @brief Checks whether an artifact filename is a safe path component.
        ///
        /// @param filename Candidate filename taken from a source artifact.
        /// @return True when the name is non-empty and free of separators and `..`.
        /// @throws None.
        bool is_safe_filename(std::string_view filename)
        {
            return !filename.empty() &&
                   filename.find("..") == std::string_view::npos &&
                   filename.find('/') == std::string_view::npos &&
                   filename.find('\\') == std::string_view::npos &&
                   filename.find('\0') == std::string_view::npos;
        }

        /// @brief Checks whether a URL may be used for a network transfer.
        ///
        /// @param url Candidate download URL.
        /// @return True for `http://` and `https://` URLs only.
        /// @throws None.
        bool is_network_url(std::string_view url)
        {
            return url.starts_with("http://") || url.starts_with("https://");
        }

        /// @brief Computes the hexadecimal message digest of a file with OpenSSL.
        ///
        /// @param path File whose contents are hashed.
        /// @param algorithm Digest name, either `sha256` or `md5`.
        /// @return Lowercase hexadecimal digest of the file contents.
        /// @throws std::runtime_error If the algorithm is unsupported or reading fails.
        std::string file_digest(const std::filesystem::path &path,
                                const std::string &algorithm)
        {
            const std::string normalized = lowercase(algorithm);
            const EVP_MD *digest_type = nullptr;
            if (normalized == "sha256")
                digest_type = EVP_sha256();
            else if (normalized == "md5")
                digest_type = EVP_md5();
            else
                throw std::runtime_error(
                    "Unsupported checksum algorithm '" + algorithm + "'.");

            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
                EVP_MD_CTX_new(), EVP_MD_CTX_free);
            if (!context || EVP_DigestInit_ex(context.get(), digest_type, nullptr) != 1)
                throw std::runtime_error(
                    "Unable to initialize checksum for " + path.string() + ".");

            std::ifstream input(path, std::ios::binary);
            if (!input)
                throw std::runtime_error(
                    "Unable to read source file for checksum: " + path.string());

            std::array<char, kHashBufferSize> buffer{};
            while (input)
            {
                input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const std::streamsize count = input.gcount();
                if (count > 0 &&
                    EVP_DigestUpdate(context.get(), buffer.data(),
                                     static_cast<std::size_t>(count)) != 1)
                    throw std::runtime_error(
                        "Unable to calculate checksum for " + path.string() + ".");
            }
            if (input.bad())
                throw std::runtime_error(
                    "Failed while reading source file for checksum: " + path.string());

            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int digest_size = 0;
            if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1)
                throw std::runtime_error(
                    "Unable to finalize checksum for " + path.string() + ".");

            std::ostringstream result;
            result << std::hex << std::setfill('0');
            for (unsigned int index = 0; index < digest_size; ++index)
                result << std::setw(2) << static_cast<unsigned int>(digest[index]);
            return result.str();
        }

        /// @brief Generates a process- and thread-unique temporary path beside a destination.
        ///
        /// @param destination Final file path that will be replaced atomically.
        /// @return Unique temporary path on the destination filesystem.
        /// @throws None.
        std::filesystem::path unique_temporary_path(
            const std::filesystem::path &destination)
        {
            static std::atomic_size_t sequence{0};
            return destination.string() + ".part-" +
                   std::to_string(static_cast<long long>(getpid())) + "-" +
                   std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
        }

        /// @brief Removes a file when it exists, ignoring a missing entry.
        ///
        /// @param path File to delete.
        /// @return True when the file no longer exists after the call.
        /// @throws None.
        bool remove_if_present(const std::filesystem::path &path)
        {
            std::error_code error;
            std::filesystem::remove(path, error);
            return !error;
        }

        /// @brief Copies a file through a temporary path and atomically renames it into place.
        ///
        /// @param source Existing verified file to copy.
        /// @param destination Final file path to replace.
        /// @return True when the copy and atomic rename both succeeded.
        /// @throws None.
        bool copy_atomically(const std::filesystem::path &source,
                             const std::filesystem::path &destination)
        {
            const std::filesystem::path temporary_path =
                unique_temporary_path(destination);
            std::error_code error;
            std::filesystem::copy_file(source, temporary_path, error);
            if (error)
            {
                remove_if_present(temporary_path);
                return false;
            }

            error.clear();
            std::filesystem::rename(temporary_path, destination, error);
            if (error)
            {
                remove_if_present(temporary_path);
                return false;
            }
            return true;
        }

        /// @brief Runs curl for one candidate URL without invoking a shell.
        ///
        /// The child process redirects stdout and stderr to `/dev/null` so parallel
        /// downloads cannot interleave progress meters. The parent only waits for the
        /// exit status and never reads child output.
        ///
        /// @param url Candidate download URL.
        /// @param part_path Temporary file receiving the transfer.
        /// @return True when curl exited with status zero.
        /// @throws std::runtime_error If the child process cannot be created.
        bool run_curl(const std::string &url, const std::filesystem::path &part_path)
        {
            const std::string connect_timeout =
                std::to_string(kConnectTimeoutSeconds);
            const std::string retries = std::to_string(kDownloadRetries);
            std::vector<std::string> arguments = {
                "curl", "-fsSL",
                "--connect-timeout", connect_timeout,
                "--retry", retries,
                "-o", part_path.string(),
                url};

            const pid_t child = fork();
            if (child < 0)
                throw std::runtime_error(
                    "Unable to start curl for " + url + ": " +
                    std::strerror(errno));
            if (child == 0)
            {
                const int dev_null = open("/dev/null", O_WRONLY);
                if (dev_null >= 0)
                {
                    (void)dup2(dev_null, STDOUT_FILENO);
                    (void)dup2(dev_null, STDERR_FILENO);
                    close(dev_null);
                }
                std::vector<char *> argv;
                argv.reserve(arguments.size() + 1);
                for (std::string &argument : arguments)
                    argv.push_back(argument.data());
                argv.push_back(nullptr);
                execvp(argv[0], argv.data());
                _exit(127);
            }

            int status = 0;
            while (waitpid(child, &status, 0) < 0)
            {
                if (errno == EINTR)
                    continue;
                return false;
            }
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }

        /// @brief Clamps a requested worker count into the supported range.
        ///
        /// @param requested Worker count supplied by the caller.
        /// @return Requested count bounded to [1, 16].
        /// @throws None.
        std::size_t clamp_parallel_jobs(std::size_t requested)
        {
            return std::clamp(requested, kMinParallelJobs, kMaxParallelJobs);
        }

        /// @brief Writes one prefetch message, optionally under a shared console mutex.
        ///
        /// @param options Prefetch options carrying the quiet flag.
        /// @param console_mutex Optional mutex serializing worker output.
        /// @param message Line to print to stdout.
        /// @param to_stderr When true, the message is written to stderr instead.
        /// @return None.
        /// @throws None.
        void log_message(const PrefetchOptions &options,
                         std::mutex *console_mutex,
                         const std::string &message,
                         bool to_stderr = false)
        {
            if (options.quiet && !to_stderr)
                return;
            std::ostream &stream = to_stderr ? std::cerr : std::cout;
            if (console_mutex != nullptr)
            {
                std::lock_guard lock(*console_mutex);
                stream << message << '\n' << std::flush;
                return;
            }
            stream << message << '\n' << std::flush;
        }

        /// @brief Stages one artifact through the sources check, cache, and download steps.
        ///
        /// @param options Prefetch options describing paths, mirrors, and verification mode.
        /// @param artifact Source artifact to stage.
        /// @param console_mutex Optional mutex serializing worker console output.
        /// @return Outcome category used to update the run summary.
        /// @throws None.
        ArtifactOutcome stage_artifact(const PrefetchOptions &options,
                                      const core::SourceArtifact &artifact,
                                      std::mutex *console_mutex)
        {
            if (!is_safe_filename(artifact.filename))
            {
                log_message(options, console_mutex,
                            "[PREFETCH] Unsafe source artifact filename: " +
                                artifact.filename,
                            true);
                return ArtifactOutcome::Failed;
            }

            const std::filesystem::path destination =
                options.sources_dir / artifact.filename;

            std::error_code status_error;
            const std::filesystem::file_status status =
                std::filesystem::symlink_status(destination, status_error);
            if (!status_error && std::filesystem::exists(status))
            {
                if (std::filesystem::is_regular_file(status) &&
                    artifact_checksum_matches(artifact, destination))
                {
                    log_message(options, console_mutex,
                                "[PREFETCH] Valid " + artifact.filename +
                                    " already present");
                    return ArtifactOutcome::AlreadyValid;
                }
                std::error_code remove_error;
                std::filesystem::remove(destination, remove_error);
                if (remove_error)
                {
                    log_message(options, console_mutex,
                                "[PREFETCH] Unable to remove corrupt source " +
                                    destination.string() + ": " +
                                    remove_error.message(),
                                true);
                    return ArtifactOutcome::Failed;
                }
                log_message(options, console_mutex,
                            "[PREFETCH] Removed corrupt " + artifact.filename +
                                " from sources");
            }

            if (!options.source_cache_dir.empty())
            {
                const std::filesystem::path cached =
                    options.source_cache_dir / artifact.filename;
                std::error_code cache_error;
                const bool cache_entry_exists =
                    std::filesystem::is_regular_file(cached, cache_error) &&
                    !cache_error;
                if (cache_entry_exists && artifact_checksum_matches(artifact, cached))
                {
                    if (copy_atomically(cached, destination))
                    {
                        log_message(options, console_mutex,
                                    "[PREFETCH] Restored " + artifact.filename +
                                        " from source cache");
                        return ArtifactOutcome::CopiedFromCache;
                    }
                    log_message(options, console_mutex,
                                "[PREFETCH] Unable to copy cached source " +
                                    cached.string(),
                                true);
                }
                else if (cache_entry_exists)
                {
                    log_message(options, console_mutex,
                                "[PREFETCH] Ignoring checksum-invalid cached " +
                                    artifact.filename);
                }
            }

            if (options.verify_only)
            {
                log_message(options, console_mutex,
                            "[PREFETCH] Missing source artifact under --verify-only: " +
                                artifact.filename,
                            true);
                return ArtifactOutcome::Failed;
            }

            const std::vector<std::string> candidates =
                resolve_artifact_urls(artifact.url, options.mirrors);
            for (const std::string &candidate : candidates)
            {
                if (!is_network_url(candidate))
                {
                    log_message(options, console_mutex,
                                "[PREFETCH] Refusing non-HTTP(S) source URL for " +
                                    artifact.filename + ": " + candidate,
                                true);
                    continue;
                }

                const std::filesystem::path part_path =
                    unique_temporary_path(destination);
                log_message(options, console_mutex,
                            "[PREFETCH] Downloading " + artifact.filename +
                                " from " + candidate);
                bool downloaded = false;
                try
                {
                    downloaded = run_curl(candidate, part_path) &&
                                 std::filesystem::is_regular_file(part_path) &&
                                 artifact_checksum_matches(artifact, part_path);
                }
                catch (const std::exception &error)
                {
                    log_message(options, console_mutex,
                                std::string("[PREFETCH] ") + error.what(), true);
                    downloaded = false;
                }

                if (!downloaded)
                {
                    remove_if_present(part_path);
                    log_message(options, console_mutex,
                                "[PREFETCH] Candidate failed for " +
                                    artifact.filename + ": " + candidate);
                    continue;
                }

                std::error_code rename_error;
                std::filesystem::rename(part_path, destination, rename_error);
                if (rename_error)
                {
                    remove_if_present(part_path);
                    log_message(options, console_mutex,
                                "[PREFETCH] Unable to place downloaded source " +
                                    artifact.filename + ": " +
                                    rename_error.message(),
                                true);
                    continue;
                }
                log_message(options, console_mutex,
                            "[PREFETCH] Downloaded " + artifact.filename);
                return ArtifactOutcome::Downloaded;
            }

            log_message(options, console_mutex,
                        "[PREFETCH] Unable to obtain source artifact " +
                            artifact.filename,
                        true);
            return ArtifactOutcome::Failed;
        }
    } // namespace

    /// @brief Verifies a local file against an artifact's recorded checksum.
    ///
    /// @param artifact Artifact describing the expected hash algorithm and digest.
    /// @param path Local file to verify.
    /// @return True when the checksum is absent or matches the file contents.
    /// @throws None.
    bool artifact_checksum_matches(const core::SourceArtifact &artifact,
                                   const std::filesystem::path &path)
    {
        if (artifact.checksum.empty())
            return true;
        try
        {
            const std::string actual = file_digest(path, artifact.hash_algo);
            return lowercase(actual) == lowercase(artifact.checksum);
        }
        catch (const std::exception &)
        {
            return false;
        }
    }

    /// @brief Expands an artifact URL into mirror-first candidate URLs.
    ///
    /// @param original_url Canonical URL recorded in the build plan.
    /// @param mirrors Original URL prefixes mapped to replacement mirror prefixes.
    /// @return Mirror URL followed by the upstream URL, or the upstream URL alone.
    /// @throws None.
    std::vector<std::string> resolve_artifact_urls(
        std::string_view original_url,
        const std::map<std::string, std::string> &mirrors)
    {
        const std::string upstream(original_url);
        const std::string *best_prefix = nullptr;
        const std::string *best_replacement = nullptr;
        for (const auto &[prefix, replacement] : mirrors)
        {
            if (prefix.empty() || !original_url.starts_with(prefix))
                continue;
            if (best_prefix == nullptr || prefix.size() > best_prefix->size())
            {
                best_prefix = &prefix;
                best_replacement = &replacement;
            }
        }

        if (best_prefix == nullptr)
            return {upstream};

        std::string mirrored = *best_replacement;
        mirrored.append(original_url.substr(best_prefix->size()));
        if (mirrored == upstream)
            return {upstream};
        return {mirrored, upstream};
    }

    /// @brief Creates a prefetcher with validated options and a prepared cache path.
    ///
    /// @param options Source, cache, mirror, and concurrency settings for the run.
    /// @throws None.
    SourcePrefetcher::SourcePrefetcher(PrefetchOptions options)
        : options_(std::move(options))
    {
        options_.parallel_jobs = clamp_parallel_jobs(options_.parallel_jobs);
    }

    /// @brief Prefetches and verifies every unique artifact referenced by a plan.
    ///
    /// @param plan Build plan whose artifacts should be staged.
    /// @return Counters describing valid, cached, downloaded, and failed artifacts.
    /// @throws std::runtime_error If the sources directory cannot be created.
    PrefetchSummary SourcePrefetcher::prefetch_plan(const core::BuildPlan &plan) const
    {
        std::error_code directory_error;
        std::filesystem::create_directories(options_.sources_dir, directory_error);
        if (directory_error)
            throw std::runtime_error(
                "Unable to create sources directory " +
                options_.sources_dir.string() + ": " +
                directory_error.message());

        std::vector<const core::SourceArtifact *> artifacts;
        std::set<std::string> unique_filenames;
        for (const std::string &node_id : plan.execution_order)
        {
            const auto node = plan.nodes.find(node_id);
            if (node == plan.nodes.end())
                continue;
            for (const core::SourceArtifact &artifact : node->second.artifacts)
            {
                if (!unique_filenames.insert(artifact.filename).second)
                    continue;
                artifacts.push_back(&artifact);
            }
        }

        PrefetchSummary summary;
        summary.total_unique = artifacts.size();
        if (artifacts.empty())
            return summary;

        std::atomic_size_t next_index{0};
        std::mutex console_mutex;
        std::mutex summary_mutex;
        const std::size_t worker_count =
            std::min(options_.parallel_jobs, artifacts.size());
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        for (std::size_t worker = 0; worker < worker_count; ++worker)
        {
            workers.emplace_back([&]
            {
                while (true)
                {
                    const std::size_t index =
                        next_index.fetch_add(1, std::memory_order_relaxed);
                    if (index >= artifacts.size())
                        return;

                    const core::SourceArtifact &artifact = *artifacts[index];
                    const ArtifactOutcome outcome =
                        stage_artifact(options_, artifact, &console_mutex);

                    std::lock_guard lock(summary_mutex);
                    switch (outcome)
                    {
                    case ArtifactOutcome::AlreadyValid:
                        ++summary.already_valid;
                        break;
                    case ArtifactOutcome::CopiedFromCache:
                        ++summary.copied_from_cache;
                        break;
                    case ArtifactOutcome::Downloaded:
                        ++summary.downloaded;
                        break;
                    case ArtifactOutcome::Failed:
                        ++summary.failed;
                        summary.failed_artifacts.push_back(artifact.filename);
                        break;
                    }
                }
            });
        }
        for (std::thread &worker : workers)
            worker.join();

        return summary;
    }

    /// @brief Ensures one artifact is present, verified, and atomically placed.
    ///
    /// @param artifact Source artifact to stage in the sources directory.
    /// @return True when a checksum-valid copy exists in the sources directory.
    /// @throws None.
    bool SourcePrefetcher::fetch_single_artifact(
        const core::SourceArtifact &artifact) const
    {
        return stage_artifact(options_, artifact, nullptr) !=
               ArtifactOutcome::Failed;
    }
} // namespace alfs::runner
