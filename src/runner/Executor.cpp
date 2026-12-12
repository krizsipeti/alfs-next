#include "alfs/runner/Executor.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/KernelFirmware.hpp"
#include "alfs/runner/Optimization.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include <curl/curl.h>
#include <openssl/evp.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <unordered_map>
#include <filesystem>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <cstdio>
#include <cstring>
#include <deque>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Maximum workers used to download one package's missing artifacts.
        constexpr std::size_t kMaxPackageDownloadWorkers = 4;

        /// @brief Atomically saves setup and package-level build state.
        ///
        /// @param checkpoint_path Path to the JSON state file.
        /// @param rootfs Target root filesystem used by the build.
        /// @param sources Directory containing source files.
        /// @param plan Global plan settings identifying this checkpoint.
        /// @param progress Build state to persist.
        /// @throws std::runtime_error If the checkpoint cannot be written or replaced atomically.
        void save_build_progress(
            const std::filesystem::path &checkpoint_path,
            const std::filesystem::path &rootfs,
            const std::filesystem::path &sources,
            const core::BuildPlan &plan,
            const BuildCheckpoint &progress)
        {
            const auto temporary_path =
                checkpoint_path.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid()));
            std::ofstream output(temporary_path, std::ios::trunc);
            if (!output)
                throw std::runtime_error("Cannot write build checkpoint: " + temporary_path);

            nlohmann::json checkpoint = {
                {"version", 7},
                {"rootfs", rootfs.string()},
                {"sources", sources.string()},
                {"profile", plan.profile},
                {"target_arch", plan.target_arch},
                {"init_system", plan.init_system},
                {"host_requirements_passed", progress.host_requirements_passed},
                {"bootstrap_completed", progress.bootstrap_completed},
                {"chroot_setup_completed", progress.chroot_setup_completed},
                {"system_config_completed", progress.system_config_completed},
                {"temp_system_saved", progress.temp_system_saved},
                {"packages", progress.packages}};
            output << checkpoint.dump(2) << '\n';
            output.close();
            if (!output)
            {
                std::error_code ec;
                std::filesystem::remove(temporary_path, ec);
                throw std::runtime_error("Failed while writing build checkpoint: " + temporary_path);
            }

            std::error_code ec;
            std::filesystem::rename(temporary_path, checkpoint_path, ec);
            if (ec)
            {
                std::error_code cleanup_error;
                std::filesystem::remove(temporary_path, cleanup_error);
                throw std::runtime_error("Unable to update build checkpoint: " + ec.message());
            }
        }

        /// @brief Removes regular .la files from standard library directories except ImageMagick.
        ///
        /// @param rootfs Target root filesystem whose libraries are pruned.
        /// @return Number of removed Libtool archive files.
        /// @throws std::runtime_error If a directory cannot be traversed or a file removed.
        std::size_t remove_obsolete_libtool_archives(
            const std::filesystem::path &rootfs)
        {
            std::size_t removed_count = 0;
            for (const std::filesystem::path &library_directory : {
                     rootfs / "usr" / "lib",
                     rootfs / "usr" / "local" / "lib"})
            {
                std::error_code status_error;
                const std::filesystem::file_status directory_status =
                    std::filesystem::symlink_status(
                        library_directory, status_error);
                if (status_error == std::errc::no_such_file_or_directory)
                    continue;
                if (status_error)
                    throw std::runtime_error(
                        "Unable to inspect library directory " +
                        library_directory.string() + ": " +
                        status_error.message());
                if (!std::filesystem::is_directory(directory_status))
                    continue;

                std::filesystem::recursive_directory_iterator current(
                    library_directory,
                    std::filesystem::directory_options::none,
                    status_error);
                if (status_error)
                    throw std::runtime_error(
                        "Unable to traverse library directory " +
                        library_directory.string() + ": " +
                        status_error.message());
                const std::filesystem::recursive_directory_iterator end;
                while (current != end)
                {
                    const std::filesystem::path entry_path = current->path();
                    const std::filesystem::file_status entry_status =
                        current->symlink_status(status_error);
                    if (status_error)
                        throw std::runtime_error(
                            "Unable to inspect library file " +
                            entry_path.string() + ": " + status_error.message());

                    if (std::filesystem::is_regular_file(entry_status) &&
                        entry_path.extension() == ".la" &&
                        entry_path.string().find("ImageMagick") ==
                            std::string::npos)
                    {
                        std::filesystem::remove(entry_path, status_error);
                        if (status_error)
                            throw std::runtime_error(
                                "Unable to remove obsolete Libtool archive " +
                                entry_path.string() + ": " +
                                status_error.message());
                        ++removed_count;
                    }

                    current.increment(status_error);
                    if (status_error)
                        throw std::runtime_error(
                            "Unable to continue traversing library directory " +
                            library_directory.string() + ": " +
                            status_error.message());
                }
            }
            return removed_count;
        }

        int run_command(const std::vector<std::string> &args)
        {
            pid_t pid = fork();
            if (pid < 0)
                throw std::runtime_error("Unable to start command '" + args.front() + "'.");
            if (pid == 0)
            {
                std::vector<char *> argv;
                argv.reserve(args.size() + 1);
                for (const auto &arg : args)
                    argv.push_back(const_cast<char *>(arg.c_str()));
                argv.push_back(nullptr);
                execvp(argv.front(), argv.data());
                std::perror(args.front().c_str());
                _exit(127);
            }

            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error("Unable to wait for artifact exporter.");
            }
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        }

        /// @brief Creates a safe filename component from a package identifier.
        ///
        /// @param node_id Package identifier to sanitize.
        /// @return A filename containing only alphanumeric characters, hyphens, and underscores.
        std::string sanitize_package_id(std::string_view node_id)
        {
            std::string result;
            result.reserve(node_id.size());
            for (const unsigned char character : node_id)
            {
                result.push_back(std::isalnum(character) != 0 ||
                                         character == '-' || character == '_'
                                     ? static_cast<char>(character)
                                     : '-');
            }
            return result.empty() ? "package" : result;
        }

        /// @brief Prints the final lines of a package log after a failed command.
        ///
        /// @param path Path to the package log file.
        void print_package_log_tail(const std::filesystem::path &path)
        {
            std::ifstream input(path);
            std::deque<std::string> tail;
            std::string line;
            while (std::getline(input, line))
            {
                if (tail.size() == 40)
                    tail.pop_front();
                tail.push_back(line);
            }
            std::cerr << "[LOG] " << path.string() << '\n';
            if (!input && !input.eof())
            {
                std::cerr << "[LOG] Unable to read package log.\n";
                return;
            }
            for (const auto &entry : tail)
                std::cerr << "  " << entry << '\n';
        }

        /// @brief Builds the chroot shell routine for safe final debug-symbol stripping.
        ///
        /// @return Bash commands that preserve active files through same-directory replacement.
        /// @throws None.
        std::string make_debug_symbol_strip_script()
        {
            return R"alfs(
if ! command -v strip >/dev/null 2>&1; then
    printf '%s\n' '[WARN] strip is unavailable inside the chroot; skipping debug-symbol stripping.' >&2
    exit 0
fi

_alfs_strip_copy_and_replace() {
    local _alfs_target="$1"
    local _alfs_mode="$2"
    local _alfs_temporary="${_alfs_target}.alfs-strip.$$"
    if ! cp -p -- "$_alfs_target" "$_alfs_temporary"; then
        rm -f -- "$_alfs_temporary"
        return 1
    fi
    if strip "$_alfs_mode" -- "$_alfs_temporary" >/dev/null 2>&1; then
        mv -f -- "$_alfs_temporary" "$_alfs_target"
    else
        rm -f -- "$_alfs_temporary"
    fi
}

for _alfs_directory in /usr/lib /usr/lib32 /usr/libx32 /lib /lib64; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        strip --strip-debug -- "$_alfs_file"
    done < <(find "$_alfs_directory" -type f -name '*.a' ! -name '*_g.a' -print0)
done

for _alfs_directory in /usr/lib /usr/lib32 /usr/libx32 /lib /lib64; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        _alfs_strip_copy_and_replace "$_alfs_file" --strip-unneeded
    done < <(find "$_alfs_directory" -type f -name '*.so*' -print0)
done

for _alfs_directory in /usr/bin /usr/sbin /bin /sbin; do
    [[ -d "$_alfs_directory" ]] || continue
    while IFS= read -r -d '' _alfs_file; do
        _alfs_strip_copy_and_replace "$_alfs_file" --strip-unneeded
    done < <(find "$_alfs_directory" -type f -perm /111 -print0)
done
)alfs";
        }

        /// @brief Formats the current wall-clock time as an ISO-8601 UTC timestamp.
        ///
        /// @return Timestamp in `YYYY-MM-DDTHH:MM:SSZ` form.
        /// @throws std::runtime_error If UTC time conversion fails.
        std::string current_utc_timestamp()
        {
            const std::time_t now = std::chrono::system_clock::to_time_t(
                std::chrono::system_clock::now());
            std::tm utc_time{};
            if (gmtime_r(&now, &utc_time) == nullptr)
                throw std::runtime_error("Unable to format the package installation timestamp.");
            std::ostringstream timestamp;
            timestamp << std::put_time(&utc_time, "%Y-%m-%dT%H:%M:%SZ");
            return timestamp.str();
        }

        /// @brief Converts a package book enum to its stable lowercase database identifier.
        ///
        /// @param book Package source book.
        /// @return Lowercase book identifier stored in the installed database.
        /// @throws None.
        std::string installed_book_name(core::BookSource book)
        {
            switch (book)
            {
            case core::BookSource::LFS:
                return "lfs";
            case core::BookSource::MLFS:
                return "mlfs";
            case core::BookSource::BLFS:
                return "blfs";
            case core::BookSource::GLFS:
                return "glfs";
            case core::BookSource::SLFS:
                return "slfs";
            case core::BookSource::Custom:
                return "custom";
            }
            return "custom";
        }

        /// @brief Records a successfully completed node in the target-resident database.
        ///
        /// @param rootfs Target root filesystem containing the database.
        /// @param database Mutable installed package state.
        /// @param plan Build metadata associated with the installation.
        /// @param node Completed package node.
        /// @param node_hash Effective content hash used for this build.
        /// @param explicit_install_packages User-requested package IDs.
        /// @param preserve_timestamp Whether an existing record's install time should remain.
        /// @throws std::runtime_error If timestamp creation or database persistence fails.
        void record_installed_package(
            const std::filesystem::path &rootfs,
            InstalledDatabase &database,
            const core::BuildPlan &plan,
            const core::PackageNode &node,
            const std::string &node_hash,
            const std::vector<std::string> &explicit_install_packages,
            bool preserve_timestamp)
        {
            const auto existing = database.packages.find(node.node_id);
            const bool was_explicit =
                existing != database.packages.end() &&
                existing->second.explicit_install;
            const bool explicitly_requested = std::any_of(
                explicit_install_packages.begin(), explicit_install_packages.end(),
                [&](const std::string &requested)
                {
                    // "blfs:xorg7-lib/libX11" requests a member of the group.
                    return requested == node.node_id ||
                           requested.starts_with(node.node_id + core::kGroupMemberSeparator);
                });
            const bool is_base_package =
                node.book == core::BookSource::LFS ||
                node.book == core::BookSource::MLFS;

            InstalledPackageRecord record;
            record.node_id = node.node_id;
            record.name = node.name;
            record.version = infer_node_version(node);
            record.book = installed_book_name(node.book);
            record.node_hash = node_hash;
            record.dependencies = node.resolved_dependencies;
            record.runtime_dependencies = node.resolved_runtime_dependencies;
            record.dependencies_recorded = true;
            record.subpackages = node.selected_subpackages;
            record.explicit_install =
                was_explicit || (explicitly_requested && !is_base_package);
            record.installed_at =
                preserve_timestamp && existing != database.packages.end() &&
                        !existing->second.installed_at.empty()
                    ? existing->second.installed_at
                    : current_utc_timestamp();

            database.schema_version = 1;
            database.distro_name = plan.distro_name;
            database.profile = plan.profile;
            database.target_arch = plan.target_arch;
            database.init_system = plan.init_system;
            database.packages.insert_or_assign(node.node_id, std::move(record));
            save_installed_database(rootfs, database);
        }

        /// @brief Converts a string to lowercase using unsigned-character-safe classification.
        ///
        /// @param value String to normalize.
        /// @return Lowercase copy of the input.
        std::string lowercase(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::tolower(ch)); });
            return value;
        }

        std::string file_digest(const std::filesystem::path &path,
                                const std::string &algorithm)
        {
            const std::string normalized_algorithm = lowercase(algorithm);
            const EVP_MD *digest_type = nullptr;
            if (normalized_algorithm == "sha256")
                digest_type = EVP_sha256();
            else if (normalized_algorithm == "md5")
                digest_type = EVP_md5();
            else
                throw std::runtime_error("Unsupported checksum algorithm '" + algorithm + "'.");

            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
                EVP_MD_CTX_new(), EVP_MD_CTX_free);
            if (!context || EVP_DigestInit_ex(context.get(), digest_type, nullptr) != 1)
                throw std::runtime_error("Unable to initialize checksum for " + path.string() + ".");

            std::ifstream input(path, std::ios::binary);
            if (!input)
                throw std::runtime_error("Unable to read source file for checksum: " + path.string());

            std::array<char, 32768> buffer{};
            while (input)
            {
                input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const std::streamsize count = input.gcount();
                if (count > 0 &&
                    EVP_DigestUpdate(context.get(), buffer.data(),
                                     static_cast<size_t>(count)) != 1)
                    throw std::runtime_error("Unable to calculate checksum for " + path.string() + ".");
            }
            if (input.bad())
                throw std::runtime_error("Failed while reading source file for checksum: " + path.string());

            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int digest_size = 0;
            if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1)
                throw std::runtime_error("Unable to finalize checksum for " + path.string() + ".");

            std::ostringstream result;
            result << std::hex << std::setfill('0');
            for (unsigned int i = 0; i < digest_size; ++i)
                result << std::setw(2) << static_cast<unsigned int>(digest[i]);
            return result.str();
        }

        void verify_artifact_checksum(const core::SourceArtifact &artifact,
                                      const std::filesystem::path &path)
        {
            if (artifact.checksum.empty())
                return;
            const std::string actual = file_digest(path, artifact.hash_algo);
            if (lowercase(actual) != lowercase(artifact.checksum))
                throw std::runtime_error(
                    "Checksum mismatch for " + artifact.filename + ": expected " +
                    artifact.checksum + ", got " + actual + ".");
        }

        /// @brief Generates a process- and thread-unique temporary path beside a cache entry.
        ///
        /// @param destination Final cache file path.
        /// @return Unique temporary path suitable for an atomic replacement.
        /// @throws None.
        std::filesystem::path unique_cache_temporary_path(
            const std::filesystem::path &destination)
        {
            static std::atomic_size_t sequence{0};
            return destination.string() + ".tmp-" +
                   std::to_string(static_cast<long long>(getpid())) + "-" +
                   std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
        }

        /// @brief Copies a file through a temporary path and atomically renames it into place.
        ///
        /// @param source Existing file to copy.
        /// @param destination Final file path to replace.
        /// @param temporary_path Unique temporary file path on the destination filesystem.
        /// @throws std::runtime_error If copying, cleanup, or atomic replacement fails.
        void copy_file_atomically(
            const std::filesystem::path &source,
            const std::filesystem::path &destination,
            const std::filesystem::path &temporary_path)
        {
            std::error_code error;
            std::filesystem::remove(temporary_path, error);
            if (error)
            {
                throw std::runtime_error(
                    "Unable to remove stale temporary copy " + temporary_path.string() +
                    ": " + error.message());
            }

            error.clear();
            const bool copied = std::filesystem::copy_file(source, temporary_path, error);
            if (!copied || error)
            {
                const std::string copy_error =
                    error ? error.message() : "file copy did not complete";
                std::error_code cleanup_error;
                std::filesystem::remove(temporary_path, cleanup_error);
                throw std::runtime_error(
                    "Unable to copy " + source.string() + " to " +
                    temporary_path.string() + ": " + copy_error);
            }

            error.clear();
            std::filesystem::rename(temporary_path, destination, error);
            if (error)
            {
                std::error_code cleanup_error;
                std::filesystem::remove(temporary_path, cleanup_error);
                throw std::runtime_error(
                    "Unable to atomically replace " + destination.string() +
                    ": " + error.message());
            }
        }

        std::string format_byte_size(std::uintmax_t bytes)
        {
            static constexpr std::array<const char *, 5> units{"B", "KiB", "MiB", "GiB", "TiB"};
            double value = static_cast<double>(bytes);
            size_t unit_index = 0;
            while (value >= 1024.0 && unit_index + 1 < units.size())
            {
                value /= 1024.0;
                ++unit_index;
            }
            std::ostringstream formatted;
            if (unit_index == 0)
            {
                formatted << bytes << " " << units[unit_index];
            }
            else
            {
                const int precision = value >= 100.0 ? 1 : 2;
                formatted << std::fixed << std::setprecision(precision) << value
                          << " " << units[unit_index];
            }
            return formatted.str();
        }

        std::string format_artifact_label(const core::PackageNode &node,
                                          const core::SourceArtifact &artifact)
        {
            if (!node.name.empty() && node.name != artifact.filename)
                return artifact.filename + " (" + node.name + ")";
            return artifact.filename;
        }

        /// @brief Tests whether a filename is a supported binary archive format.
        ///
        /// @param filename Artifact filename to inspect.
        /// @return True when the filename uses a recognized archive suffix.
        /// @throws None.
        bool is_binary_archive_filename(std::string_view filename)
        {
            std::string lowercase_filename(filename);
            std::transform(
                lowercase_filename.begin(), lowercase_filename.end(),
                lowercase_filename.begin(),
                [](unsigned char character)
                {
                    return static_cast<char>(std::tolower(character));
                });
            return lowercase_filename.ends_with(".tar.xz") ||
                   lowercase_filename.ends_with(".tar.gz") ||
                   lowercase_filename.ends_with(".tar.bz2") ||
                   lowercase_filename.ends_with(".tar.zst") ||
                   lowercase_filename.ends_with(".tgz") ||
                   lowercase_filename.ends_with(".tar") ||
                   lowercase_filename.ends_with(".zip");
        }

        /// @brief Detects an HTML landing page at the start of a downloaded file.
        ///
        /// @param path Downloaded artifact path to inspect.
        /// @return True when the first 512 bytes begin with an HTML document tag.
        /// @throws std::runtime_error If the artifact cannot be opened or read.
        bool has_html_document_prefix(const std::filesystem::path &path)
        {
            std::ifstream input(path, std::ios::binary);
            if (!input)
            {
                throw std::runtime_error(
                    "Unable to inspect downloaded archive " + path.string() + ".");
            }

            std::array<char, 512> bytes{};
            input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (input.bad())
            {
                throw std::runtime_error(
                    "Unable to read downloaded archive " + path.string() + ".");
            }

            const std::size_t length =
                static_cast<std::size_t>(input.gcount());
            std::size_t first = 0;
            while (first < length &&
                   std::isspace(static_cast<unsigned char>(bytes[first])) != 0)
            {
                ++first;
            }
            std::string prefix(bytes.data() + first, length - first);
            std::transform(
                prefix.begin(), prefix.end(), prefix.begin(),
                [](unsigned char character)
                {
                    return static_cast<char>(std::tolower(character));
                });
            return prefix.starts_with("<!doctype html") ||
                   prefix.starts_with("<html");
        }

        /// @brief Tracks terminal and periodic logging state for one source download.
        struct DownloadProgressState
        {
            std::string label;
            std::string filename;
            std::mutex *output_mutex = nullptr;
            std::atomic_size_t *completed_count = nullptr;
            size_t total_count = 0;
            bool is_tty = false;
            int last_percent = -1;
            curl_off_t last_dlnow = -1;
            std::chrono::steady_clock::time_point last_render{};
            std::chrono::steady_clock::time_point last_live_log{};
            bool rendered_any = false;
        };

        /// @brief Renders serialized progress updates for one artifact transfer.
        ///
        /// @param state Transfer label, batch counters, terminal mode, and last-rendered progress.
        /// @param dltotal Total transfer size, when known.
        /// @param dlnow Bytes transferred so far.
        /// @param force Whether to render even if the state did not change.
        void render_download_progress(DownloadProgressState &state,
                                      curl_off_t dltotal,
                                      curl_off_t dlnow,
                                      bool force = false)
        {
            if (!state.is_tty)
                return;

            const auto now = std::chrono::steady_clock::now();
            int percent = -1;
            if (dltotal > 0)
            {
                const curl_off_t clamped = std::clamp(dlnow, curl_off_t{0}, dltotal);
                percent = static_cast<int>((clamped * 100) / dltotal);
            }

            const bool elapsed = !state.rendered_any ||
                                 (now - state.last_render) >= std::chrono::milliseconds(150);
            if (!force && state.rendered_any &&
                percent == state.last_percent &&
                (!elapsed || dlnow == state.last_dlnow))
            {
                return;
            }

            std::ostringstream line;
            const size_t completed = state.completed_count->load(std::memory_order_relaxed);
            line << "\r\033[K[FETCH] (" << completed << "/" << state.total_count
                 << ") " << state.label << ": ";
            if (percent >= 0)
            {
                line << std::setw(3) << percent << "% ("
                     << format_byte_size(static_cast<std::uintmax_t>(std::max(dlnow, curl_off_t{0})))
                     << " / "
                     << format_byte_size(static_cast<std::uintmax_t>(dltotal)) << ")";
            }
            else if (dlnow > 0)
            {
                line << "--% ("
                     << format_byte_size(static_cast<std::uintmax_t>(dlnow)) << ")";
            }
            else
            {
                line << "  0%";
            }

            std::lock_guard lock(*state.output_mutex);
            std::cout << line.str() << std::flush;
            state.rendered_any = true;
            state.last_percent = percent;
            state.last_dlnow = dlnow;
            state.last_render = now;
        }

        /// @brief Logs transfer progress no more than once every five seconds.
        ///
        /// @param state Transfer filename, output lock, and last-log timestamp.
        /// @param dltotal Total transfer size, when known.
        /// @param dlnow Bytes transferred so far.
        /// @return None.
        /// @throws None.
        void log_download_progress(
            DownloadProgressState &state,
            curl_off_t dltotal,
            curl_off_t dlnow)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - state.last_live_log < std::chrono::seconds(5))
            {
                return;
            }

            std::ostringstream line;
            line << "[FETCH] " << state.filename << ": ";
            if (dltotal > 0)
            {
                const curl_off_t clamped =
                    std::clamp(dlnow, curl_off_t{0}, dltotal);
                const double percentage =
                    static_cast<double>(clamped) * 100.0 /
                    static_cast<double>(dltotal);
                line << std::fixed << std::setprecision(1)
                     << percentage << "% ("
                     << format_byte_size(static_cast<std::uintmax_t>(clamped))
                     << " / "
                     << format_byte_size(static_cast<std::uintmax_t>(dltotal))
                     << ")";
            }
            else
            {
                line << format_byte_size(static_cast<std::uintmax_t>(
                            std::max(dlnow, curl_off_t{0})))
                     << " downloaded";
            }
            line << '\n';

            std::lock_guard lock(*state.output_mutex);
            if (state.is_tty)
            {
                std::cout << "\r\033[K";
            }
            std::cout << line.str() << std::flush;
            state.last_live_log = now;
        }

        size_t curl_write_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
        {
            auto *output = static_cast<std::ofstream *>(userdata);
            const size_t total = size * nmemb;
            if (total == 0)
                return 0;
            output->write(ptr, static_cast<std::streamsize>(total));
            return *output ? total : 0;
        }

        /// @brief Emits terminal and periodic progress for an active curl transfer.
        ///
        /// @param clientp Pointer to the transfer's DownloadProgressState.
        /// @param dltotal Total download size, or zero when unknown.
        /// @param dlnow Bytes received so far.
        /// @param ultotal Upload size, unused for source downloads.
        /// @param ulnow Bytes uploaded, unused for source downloads.
        /// @return Zero to continue the transfer.
        /// @throws None.
        int curl_progress_callback(void *clientp,
                                   curl_off_t dltotal,
                                   curl_off_t dlnow,
                                   curl_off_t /*ultotal*/,
                                   curl_off_t /*ulnow*/)
        {
            auto *state = static_cast<DownloadProgressState *>(clientp);
            log_download_progress(*state, dltotal, dlnow);
            render_download_progress(*state, dltotal, dlnow);
            return 0;
        }

        /// @brief Determines whether a curl or HTTP failure is safe to retry.
        ///
        /// @param code Curl result for the completed transfer.
        /// @param http_code HTTP response code, or zero when unavailable.
        /// @return True for rate limits, access challenges, server errors, and transient
        /// transport failures.
        /// @throws None.
        bool is_retryable_curl_error(CURLcode code, long http_code)
        {
            if (code == CURLE_HTTP_RETURNED_ERROR)
                return http_code == 403 || http_code == 408 || http_code == 429 ||
                       (http_code >= 500 && http_code <= 599);
            return code == CURLE_COULDNT_RESOLVE_HOST ||
                   code == CURLE_COULDNT_CONNECT ||
                   code == CURLE_PARTIAL_FILE ||
                   code == CURLE_OPERATION_TIMEDOUT ||
                   code == CURLE_SSL_CONNECT_ERROR ||
                   code == CURLE_GOT_NOTHING ||
                   code == CURLE_SEND_ERROR ||
                   code == CURLE_RECV_ERROR;
        }

        void ensure_curl_initialized()
        {
            static std::once_flag init_flag;
            static CURLcode init_result = CURLE_OK;
            std::call_once(init_flag, []()
                           { init_result = curl_global_init(CURL_GLOBAL_DEFAULT); });
            if (init_result != CURLE_OK)
                throw std::runtime_error(
                    std::string("Unable to initialize libcurl: ") +
                    curl_easy_strerror(init_result));
        }

        /// @brief Downloads one source artifact from a candidate URL with bounded retries.
        ///
        /// @param node Package referencing the source artifact.
        /// @param artifact Source artifact whose filename and label describe the transfer.
        /// @param url Candidate download URL, either a mirror or the upstream location.
        /// @param part_path Temporary destination for the download.
        /// @param output_mutex Mutex protecting shared terminal progress output.
        /// @param completed_count Atomic counter for artifacts whose transfers completed.
        /// @param total_count Total number of missing artifacts in the download batch.
        /// @return None.
        /// @throws std::runtime_error If the transfer or temporary-file operation fails.
        void download_artifact(const core::PackageNode &node,
                               const core::SourceArtifact &artifact,
                               const std::string &url,
                               const std::filesystem::path &part_path,
                               std::mutex &output_mutex,
                               std::atomic_size_t &completed_count,
                               size_t total_count)
        {
            ensure_curl_initialized();

            DownloadProgressState progress;
            progress.label = format_artifact_label(node, artifact);
            progress.filename = artifact.filename;
            progress.output_mutex = &output_mutex;
            progress.completed_count = &completed_count;
            progress.total_count = total_count;
            progress.is_tty = isatty(STDOUT_FILENO) == 1;

            if (progress.is_tty)
                render_download_progress(progress, 0, 0, true);
            else
            {
                std::lock_guard lock(output_mutex);
                const size_t completed = completed_count.load(std::memory_order_relaxed);
                std::cout << "[FETCH] (" << completed << "/" << total_count
                          << ") Downloading " << progress.label << "...\n" << std::flush;
            }

            static constexpr int max_attempts = 5;
            static constexpr std::array<long long, max_attempts - 1>
                retry_backoff_seconds{2, 5, 12, 25};
            static constexpr std::array<std::string_view, 4> user_agents = {
                "Wget/1.21.4",
                "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) Gecko/20100101 Firefox/136.0",
                "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
                "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36",
                "curl/8.12.1"};
            std::size_t user_agent_index = 0;
            CURLcode last_code = CURLE_OK;
            long last_http_code = 0;
            std::string last_error;

            for (int attempt = 1; attempt <= max_attempts; ++attempt)
            {
                std::ofstream output(part_path, std::ios::binary | std::ios::trunc);
                if (!output)
                {
                    if (progress.rendered_any)
                    {
                        std::lock_guard lock(output_mutex);
                        std::cout << '\n';
                    }
                    throw std::runtime_error(
                        "Unable to open temporary download file " + part_path.string() + ".");
                }

                std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(
                    curl_easy_init(), curl_easy_cleanup);
                if (!curl)
                {
                    if (progress.rendered_any)
                    {
                        std::lock_guard lock(output_mutex);
                        std::cout << '\n';
                    }
                    throw std::runtime_error("Unable to allocate curl transfer handle.");
                }

                std::array<char, CURL_ERROR_SIZE> error_buffer{};
                progress.last_percent = -1;
                progress.last_dlnow = -1;

                curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
                curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 30L);
                curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1024L);
                curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 45L);
                curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 900L);
                curl_easy_setopt(
                    curl.get(), CURLOPT_USERAGENT,
                    user_agents[user_agent_index].data());
                curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, curl_write_callback);
                curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &output);
                curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, curl_progress_callback);
                curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &progress);
                curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, error_buffer.data());

                progress.last_live_log = std::chrono::steady_clock::now();
                last_code = curl_easy_perform(curl.get());
                last_http_code = 0;
                curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &last_http_code);
                output.close();
                const bool html_landing_page =
                    last_code == CURLE_OK && output &&
                    is_binary_archive_filename(artifact.filename) &&
                    has_html_document_prefix(part_path);
                if (html_landing_page)
                {
                    last_code = CURLE_HTTP_RETURNED_ERROR;
                    last_http_code = 403;
                    last_error =
                        "server returned an HTML challenge or landing page instead of an archive";
                }

                if (last_code == CURLE_OK && output)
                {
                    std::error_code size_error;
                    const auto final_size = std::filesystem::file_size(part_path, size_error);
                    if (size_error)
                    {
                        if (progress.rendered_any)
                        {
                            std::lock_guard lock(output_mutex);
                            std::cout << '\n';
                        }
                        throw std::runtime_error(
                            "Unable to inspect downloaded source file " + part_path.string() +
                            ": " + size_error.message());
                    }
                    if (progress.is_tty)
                    {
                        std::lock_guard lock(output_mutex);
                        const size_t completed =
                            completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        std::cout << "\r\033[K";
                        std::cout << "[FETCH] (" << completed << "/" << total_count
                                  << ") " << progress.label << ": 100% ("
                                  << format_byte_size(final_size) << ")\n"
                                  << std::flush;
                    }
                    else
                    {
                        std::lock_guard lock(output_mutex);
                        const size_t completed =
                            completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        std::cout << "[FETCH] (" << completed << "/" << total_count
                                  << ") " << progress.label << ": 100% ("
                                  << format_byte_size(final_size) << ")\n"
                                  << std::flush;
                    }
                    return;
                }

                if (!html_landing_page)
                {
                    if (last_code == CURLE_OK && !output)
                        last_error = "Failed while writing downloaded file " + part_path.string();
                    else if (error_buffer[0] != '\0')
                        last_error = error_buffer.data();
                    else
                        last_error = curl_easy_strerror(last_code);
                }

                if (attempt < max_attempts && is_retryable_curl_error(last_code, last_http_code))
                {
                    long long retry_delay = retry_backoff_seconds[
                        static_cast<std::size_t>(attempt - 1)];
                    if (last_http_code == 429 || last_http_code == 503)
                    {
                        curl_off_t retry_after = 0;
                        if (curl_easy_getinfo(
                                curl.get(), CURLINFO_RETRY_AFTER, &retry_after) == CURLE_OK &&
                            retry_after > 0)
                        {
                            const long long bounded_retry_after =
                                std::clamp<long long>(
                                    static_cast<long long>(retry_after), 1LL, 60LL);
                            retry_delay = std::max(retry_delay, bounded_retry_after);
                        }
                    }

                    if (last_http_code == 403 || last_http_code == 429)
                    {
                        if (user_agent_index == 0)
                        {
                            user_agent_index = 1;
                        }
                        else if (user_agent_index == 1)
                        {
                            user_agent_index = 2;
                        }
                        else
                        {
                            user_agent_index = 1;
                        }
                    }
                    else
                    {
                        user_agent_index =
                            (user_agent_index + 1) % user_agents.size();
                    }

                    const std::string_view user_agent_profile =
                        user_agent_index == 1 || user_agent_index == 2
                            ? "browser"
                            : (user_agent_index == 0 ? "Wget" : "curl");
                    const std::string retry_reason = last_http_code > 0
                        ? "HTTP " + std::to_string(last_http_code)
                        : last_error;
                    {
                        std::lock_guard lock(output_mutex);
                        std::cout << "[FETCH] Retrying " << artifact.filename
                                  << " after " << retry_reason << " in "
                                  << retry_delay << "s (attempt " << attempt
                                  << "/" << max_attempts << "), using "
                                  << user_agent_profile << " User-Agent...\n"
                                  << std::flush;
                    }
                    std::this_thread::sleep_for(
                        std::chrono::seconds(retry_delay));
                    continue;
                }
                break;
            }

            if (progress.rendered_any)
            {
                std::lock_guard lock(output_mutex);
                std::cout << '\n';
            }

            std::error_code remove_error;
            std::filesystem::remove(part_path, remove_error);
            throw std::runtime_error(
                "Unable to download " + artifact.filename + ": " + last_error + ".");
        }

        bool is_archive_filename(const std::string &filename)
        {
            return filename.ends_with(".tar.xz") || filename.ends_with(".tar.gz") ||
                   filename.ends_with(".tar.bz2") || filename.ends_with(".tar.zst") ||
                   filename.ends_with(".tgz") || filename.ends_with(".tar");
        }

        std::string archive_stem(const std::string &filename)
        {
            for (const std::string_view suffix :
                 {".tar.xz", ".tar.gz", ".tar.bz2", ".tar.zst", ".tgz", ".tar"})
            {
                if (filename.ends_with(suffix))
                    return filename.substr(0, filename.size() - suffix.size());
            }
            return filename;
        }

        /// @brief Quotes a string as one shell argument using single quotes.
        ///
        /// @param value Argument text to quote.
        /// @return A shell-safe single-quoted representation of the argument.
        /// @throws None.
        std::string shell_quote(std::string_view value)
        {
            std::string quoted = "'";
            for (const char character : value)
            {
                if (character == '\'')
                    quoted += "'\\''";
                else
                    quoted.push_back(character);
            }
            quoted.push_back('\'');
            return quoted;
        }

        /// @brief Runs a package command from its extracted source tree and returns to sources.
        ///
        /// @param command Package or setup command to execute.
        /// @param source_dir Host path to the extracted source tree.
        /// @param sources_dir Host path to the sources directory.
        /// @param context Execution context controlling the in-sandbox paths.
        /// @return A script that enters the source tree, runs the command, and returns to sources.
        /// @throws None.
        std::string command_in_source_tree(
            std::string_view command,
            const std::filesystem::path &source_dir,
            const std::filesystem::path &sources_dir,
            core::ExecContext context)
        {
            const std::filesystem::path sandbox_sources_dir =
                context == core::ExecContext::HostCrossUser
                    ? sources_dir
                    : std::filesystem::path("/sources");
            const std::filesystem::path sandbox_source_dir =
                sandbox_sources_dir / source_dir.filename();
            return "cd -- " + shell_quote(sandbox_source_dir.string()) + "\n" +
                   std::string(command) + "\ncd -- " +
                   shell_quote(sandbox_sources_dir.string());
        }

        /// @brief Finds the end of one simple shell command, honoring continuations.
        ///
        /// @param command Shell command block.
        /// @param start Offset of the command word.
        /// @return Offset of the next unquoted newline, `;`, `|`, or `&&`, or the length.
        /// @throws None.
        std::size_t find_simple_command_end(std::string_view command, std::size_t start)
        {
            bool single_quoted = false;
            bool double_quoted = false;
            for (std::size_t index = start; index < command.size(); ++index)
            {
                const char character = command[index];
                if (character == '\\' && !single_quoted)
                {
                    ++index;
                    if (index < command.size() && command[index] == '\r' &&
                        index + 1 < command.size() && command[index + 1] == '\n')
                        ++index;
                    continue;
                }
                if (character == '\'' && !double_quoted)
                {
                    single_quoted = !single_quoted;
                    continue;
                }
                if (character == '"' && !single_quoted)
                {
                    double_quoted = !double_quoted;
                    continue;
                }
                if (!single_quoted && !double_quoted &&
                    (character == '\n' || character == ';' || character == '|' ||
                     (character == '&' && index + 1 < command.size() &&
                      command[index + 1] == '&')))
                    return index;
            }
            return command.size();
        }

        /// @brief Replaces network downloads in a grouped "Downloading" step.
        ///
        /// @details Grouped BLFS/GLFS pages (Xorg libraries, applications,
        /// fonts, KDE Frameworks, ...) download their tarballs with `wget`
        /// into a subdirectory such as `/sources/lib`. Build steps run without
        /// network access and the executor has already verified every
        /// artifact into the sources directory, so the download command is
        /// replaced by one that links (or copies) the verified files into that
        /// subdirectory. Commands without `wget`/`curl` are returned unchanged.
        ///
        /// @param command Original download-step command.
        /// @param node Package whose verified artifacts should be staged.
        /// @return Offline-safe command text.
        /// @throws None.
        std::string stage_grouped_downloads_offline(
            const std::string &command,
            const core::PackageNode &node)
        {
            static const std::regex network_tool(R"((^|[\s|;&(])(wget|curl)\s)");
            if (!std::regex_search(command, network_tool))
                return command;

            static const std::regex directory_pattern(
                R"(mkdir(?:\s+-[[:alpha:]]+)*\s+([[:alnum:]_.-]+)\s*&&\s*cd\s+\1\b)");
            std::smatch match;
            std::string directory;
            if (std::regex_search(command, match, directory_pattern))
                directory = match[1].str();

            std::vector<std::string> filenames;
            for (const core::SourceArtifact &artifact : node.artifacts)
            {
                if (!artifact.filename.empty() &&
                    std::find(filenames.begin(), filenames.end(), artifact.filename) ==
                        filenames.end())
                    filenames.push_back(artifact.filename);
            }

            std::string staged =
                "# [alfs] Offline build: sources were verified by the executor; "
                "the book's download command is replaced.\n";
            if (directory.empty() || filenames.empty())
                return staged + ":";

            staged += "mkdir -p " + shell_quote(directory) + " &&\ncd " +
                      shell_quote(directory) + " &&\nfor _alfs_src in";
            for (const std::string &filename : filenames)
                staged += " " + shell_quote(filename);
            staged +=
                "; do\n"
                "  [ -e \"$_alfs_src\" ] || ln \"../$_alfs_src\" \"$_alfs_src\" 2>/dev/null ||"
                " cp \"../$_alfs_src\" \"$_alfs_src\" || exit 1\n"
                "done";
            return staged;
        }

        /// @brief Normalizes a package or archive name for primary-source matching.
        ///
        /// @param name Name, XML ID, node ID, or archive stem to normalize.
        /// @return Lowercase alphanumeric-only package name.
        /// @throws None.
        std::string normalize_primary_name(std::string_view name)
        {
            std::string normalized;
            for (const unsigned char character : name)
            {
                if (std::isalnum(character) != 0)
                   normalized.push_back(
                       static_cast<char>(std::tolower(character)));
            }
            return normalized;
        }

        /// @brief Selects the archive most likely to contain the package source tree.
        ///
        /// @param node Package node whose primary source is being selected.
        /// @param artifacts Non-patch archive candidates in package order.
        /// @return Pointer to the best matching archive, or the first archive when no name matches.
        /// @throws None.
        const core::SourceArtifact *select_primary_archive(
            const core::PackageNode &node,
            const std::vector<core::SourceArtifact> &artifacts)
        {
            const core::SourceArtifact *fallback = nullptr;
            const std::string xml_name =
                normalize_primary_name(node.xml_id);
            const std::string package_name =
                normalize_primary_name(node.name);
            const std::string node_name =
                normalize_primary_name(
                   node.node_id.find(':') == std::string::npos
                       ? node.node_id
                       : std::string_view(node.node_id).substr(
                             node.node_id.find(':') + 1));

            for (const core::SourceArtifact &artifact : artifacts)
            {
                if (artifact.is_patch ||
                   !is_archive_filename(artifact.filename))
                   continue;
                if (fallback == nullptr)
                   fallback = &artifact;

                const std::string stem =
                   normalize_primary_name(archive_stem(artifact.filename));
                if (!xml_name.empty() && stem == xml_name)
                   return &artifact;
            }
            for (const core::SourceArtifact &artifact : artifacts)
            {
                if (artifact.is_patch ||
                   !is_archive_filename(artifact.filename))
                   continue;
                const std::string stem =
                   normalize_primary_name(archive_stem(artifact.filename));
                for (const std::string &candidate :
                    {xml_name, node_name, package_name})
                {
                   if (!candidate.empty() &&
                       (stem.find(candidate) == 0 ||
                        candidate.find(stem) == 0))
                       return &artifact;
                }
            }
            return fallback;
        }

        bool has_path_entry(const std::filesystem::path &path)
        {
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(path, ec);
            if (ec == std::errc::no_such_file_or_directory)
                return false;
            if (ec)
                throw std::runtime_error(
                    "Unable to inspect system configuration path " + path.string() +
                    ": " + ec.message());
            return status.type() != std::filesystem::file_type::not_found;
        }

        void write_file_if_missing(
            const std::filesystem::path &path,
            const std::string &contents)
        {
            if (has_path_entry(path))
                return;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (!output)
                throw std::runtime_error(
                    "Unable to create system configuration file " + path.string() + ".");
            output << contents;
            output.close();
            if (!output)
                throw std::runtime_error(
                    "Failed while writing system configuration file " + path.string() + ".");
        }

        /// @brief Replaces known template tokens in an existing regular configuration file.
        ///
        /// @param path File to inspect; symlinks and missing paths are left untouched.
        /// @param replacements Ordered token and replacement string pairs.
        /// @return True when the file contents were changed.
        /// @throws std::runtime_error If the file cannot be read or rewritten.
        bool replace_file_placeholders(
            const std::filesystem::path &path,
            const std::vector<std::pair<std::string, std::string>> &replacements)
        {
            std::error_code status_error;
            const std::filesystem::file_status status =
                std::filesystem::symlink_status(path, status_error);
            if (status_error == std::errc::no_such_file_or_directory)
                return false;
            if (status_error)
                throw std::runtime_error(
                    "Unable to inspect network configuration file " +
                    path.string() + ": " + status_error.message());
            if (!std::filesystem::is_regular_file(status))
                return false;

            std::ifstream input(path, std::ios::binary);
            if (!input)
                throw std::runtime_error(
                    "Unable to read network configuration file " +
                    path.string() + ".");
            std::string contents{
                std::istreambuf_iterator<char>(input),
                std::istreambuf_iterator<char>()};
            if (input.bad())
                throw std::runtime_error(
                    "Failed while reading network configuration file " +
                    path.string() + ".");

            bool changed = false;
            for (const auto &[placeholder, value] : replacements)
            {
                if (placeholder.empty() || value.empty())
                    continue;
                std::size_t position = 0;
                while ((position = contents.find(placeholder, position)) !=
                       std::string::npos)
                {
                    contents.replace(position, placeholder.size(), value);
                    position += value.size();
                    changed = true;
                }
            }
            if (!changed)
                return false;

            std::ofstream output(
                path, std::ios::binary | std::ios::trunc);
            if (!output)
                throw std::runtime_error(
                    "Unable to update network configuration file " +
                    path.string() + ".");
            output.write(contents.data(),
                         static_cast<std::streamsize>(contents.size()));
            output.close();
            if (!output)
                throw std::runtime_error(
                    "Failed while writing network configuration file " +
                    path.string() + ".");
            return true;
        }

        /// @brief Applies configured systemd network values to standard book placeholders.
        ///
        /// @param rootfs Target root filesystem containing generated network files.
        /// @param plan Plan metadata and optional network values.
        /// @return None.
        /// @throws std::runtime_error If a target network file cannot be inspected or updated.
        void apply_systemd_network_overrides(
            const std::filesystem::path &rootfs,
            const core::BuildPlan &plan)
        {
            if (plan.init_system != "systemd")
                return;

            const core::SystemConfig &system = plan.system;
            std::vector<std::pair<std::string, std::string>> network_replacements;
            if (!system.network_device.empty())
                network_replacements.emplace_back(
                    "<network-device-name>", system.network_device);
            if (!system.ip_address.empty())
            {
                network_replacements.emplace_back(
                    "192.168.0.2/24", system.ip_address);
                network_replacements.emplace_back(
                    "192.168.0.2", system.ip_address);
            }
            if (!system.gateway.empty())
                network_replacements.emplace_back(
                    "192.168.0.1", system.gateway);

            if (!network_replacements.empty())
            {
                const std::filesystem::path network_directory =
                    rootfs / "etc" / "systemd" / "network";
                std::error_code directory_error;
                const std::filesystem::file_status directory_status =
                    std::filesystem::symlink_status(
                        network_directory, directory_error);
                if (directory_error != std::errc::no_such_file_or_directory &&
                    directory_error)
                {
                    throw std::runtime_error(
                        "Unable to inspect systemd network directory " +
                        network_directory.string() + ": " +
                        directory_error.message());
                }
                if (!directory_error &&
                    std::filesystem::is_directory(directory_status))
                {
                    std::filesystem::directory_iterator current(
                        network_directory,
                        std::filesystem::directory_options::none,
                        directory_error);
                    if (directory_error)
                        throw std::runtime_error(
                            "Unable to list systemd network directory " +
                            network_directory.string() + ": " +
                            directory_error.message());
                    const std::filesystem::directory_iterator end;
                    while (current != end)
                    {
                        if (current->path().extension() == ".network")
                        {
                            (void)replace_file_placeholders(
                                current->path(), network_replacements);
                        }
                        current.increment(directory_error);
                        if (directory_error)
                            throw std::runtime_error(
                                "Unable to continue listing systemd network directory " +
                                network_directory.string() + ": " +
                                directory_error.message());
                    }
                }
            }

            std::vector<std::pair<std::string, std::string>> resolver_replacements;
            if (!system.dns_server.empty())
                resolver_replacements.emplace_back(
                    "192.168.0.1", system.dns_server);
            if (!system.domain_name.empty())
                resolver_replacements.emplace_back(
                    "<Your Domain Name>", system.domain_name);
            if (!resolver_replacements.empty())
            {
                (void)replace_file_placeholders(
                    rootfs / "etc" / "resolv.conf",
                    resolver_replacements);
            }
        }

        bool is_default_hosts_file(
            const std::filesystem::path &path,
            const std::string &hostname)
        {
            std::ifstream input(path);
            if (!input)
                return false;
            bool has_ipv4_localhost = false;
            bool has_ipv6_localhost = false;
            std::string line;
            while (std::getline(input, line))
            {
                std::istringstream fields(line);
                std::vector<std::string> tokens;
                std::string token;
                while (fields >> token)
                    tokens.push_back(std::move(token));
                if (tokens.empty() || tokens.front().starts_with("#"))
                    continue;
                if ((tokens.size() == 2 || tokens.size() == 3) &&
                    tokens[0] == "127.0.0.1" && tokens[1] == "localhost" &&
                    (tokens.size() == 2 || tokens[2] == hostname))
                {
                    has_ipv4_localhost = true;
                }
                else if (tokens.size() == 2 && tokens[0] == "::1" &&
                         tokens[1] == "localhost")
                {
                    has_ipv6_localhost = true;
                }
                else
                {
                    return false;
                }
            }
            return !input.bad() && has_ipv4_localhost && has_ipv6_localhost;
        }

        std::string os_release_quoted(std::string_view value)
        {
            std::string escaped;
            escaped.reserve(value.size());
            for (const char ch : value)
            {
                if (ch == '\n' || ch == '\r')
                    throw std::runtime_error("System release values must be single-line.");
                if (ch == '\\' || ch == '"')
                    escaped.push_back('\\');
                escaped.push_back(ch);
            }
            return "\"" + escaped + "\"";
        }

        std::string release_id(std::string_view name)
        {
            std::string result;
            for (const unsigned char ch : name)
            {
                if (std::isalnum(ch))
                    result.push_back(static_cast<char>(std::tolower(ch)));
                else if (!result.empty() && result.back() != '-')
                    result.push_back('-');
            }
            while (!result.empty() && result.back() == '-')
                result.pop_back();
            return result.empty() ? "custom-lfs" : result;
        }

        std::string fstab_field(std::string_view value)
        {
            std::string escaped;
            for (const char ch : value)
            {
                if (ch == ' ')
                    escaped += "\\040";
                else if (ch == '\t')
                    escaped += "\\011";
                else if (ch == '\\')
                    escaped += "\\134";
                else
                    escaped.push_back(ch);
            }
            return escaped;
        }

        /// @brief Creates missing Chapter 9-10 files and applies configured systemd network values.
        ///
        /// @param rootfs Target root filesystem being prepared.
        /// @param plan Plan containing system identity and network settings.
        /// @return None.
        /// @throws std::runtime_error If configuration values are unsafe or files cannot be written.
        void write_system_configuration(
            const std::filesystem::path &rootfs,
            const core::BuildPlan &plan)
        {
            const std::filesystem::path canonical_rootfs =
                std::filesystem::weakly_canonical(rootfs);
            if (canonical_rootfs == canonical_rootfs.root_path())
                throw std::runtime_error(
                    "Refusing to write target system configuration into the host root directory.");

            const core::SystemConfig &system = plan.system;
            const std::string hostname = system.hostname.empty() ? "lfs" : system.hostname;
            const std::string timezone = system.timezone.empty() ? "UTC" : system.timezone;
            const std::string locale = system.locale.empty() ? "C.UTF-8" : system.locale;
            const std::string keymap = system.keymap.empty() ? "us" : system.keymap;
            const std::string root_device =
                system.root_device.empty() ? "/dev/sda2" : system.root_device;
            const std::string root_fstype =
                system.root_fstype.empty() ? "ext4" : system.root_fstype;
            const std::filesystem::path timezone_relative(timezone);
            if (timezone_relative.is_absolute() ||
                std::any_of(timezone_relative.begin(), timezone_relative.end(),
                            [](const std::filesystem::path &part)
                            { return part == ".."; }))
                throw std::runtime_error("Configured timezone must be a relative zoneinfo path.");
            const std::filesystem::path zoneinfo =
                rootfs / "usr" / "share" / "zoneinfo" / timezone_relative;
            if (std::any_of(hostname.begin(), hostname.end(),
                            [](unsigned char ch)
                            { return !std::isalnum(ch) && ch != '-' && ch != '.'; }))
                throw std::runtime_error(
                    "Configured hostname must contain only letters, digits, dots, and hyphens.");
            for (const auto &[value, name] : {
                     std::pair<std::string_view, std::string_view>{hostname, "hostname"},
                     {timezone, "timezone"}, {locale, "locale"}, {keymap, "keymap"},
                     {root_device, "root device"}, {root_fstype, "root filesystem type"},
                     {system.network_device, "network device"},
                     {system.ip_address, "IP address"},
                     {system.gateway, "gateway"},
                     {system.dns_server, "DNS server"},
                     {system.domain_name, "domain name"}})
            {
                if (value.find_first_of("\r\n") != std::string_view::npos)
                    throw std::runtime_error(
                        "Configured " + std::string(name) + " must be single-line.");
            }

            const std::filesystem::path etc = rootfs / "etc";
            write_file_if_missing(etc / "hostname", hostname + "\n");
            write_file_if_missing(
                etc / "profile",
                "if [ -d /etc/profile.d ]; then\n"
                "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                "    if [ -r \"$_alfs_profile\" ]; then\n"
                "      . \"$_alfs_profile\" || true\n"
                "    fi\n"
                "  done\n"
                "  unset _alfs_profile\n"
                "fi\n");

            const std::filesystem::path hosts = etc / "hosts";
            const std::string hosts_contents =
                "127.0.0.1 localhost\n"
                "127.0.1.1 " + hostname + "\n"
                "::1 localhost\n";
            if (!has_path_entry(hosts))
                write_file_if_missing(hosts, hosts_contents);
            else
            {
                std::error_code status_error;
                const auto status = std::filesystem::symlink_status(hosts, status_error);
                if (status_error)
                    throw std::runtime_error(
                        "Unable to inspect hosts file " + hosts.string() + ": " +
                        status_error.message());
                if (status.type() == std::filesystem::file_type::regular &&
                    is_default_hosts_file(hosts, hostname))
                {
                    std::ofstream output(hosts, std::ios::binary | std::ios::trunc);
                    if (!output)
                        throw std::runtime_error("Unable to update default " + hosts.string() + ".");
                    output << hosts_contents;
                    output.close();
                    if (!output)
                        throw std::runtime_error("Failed while writing " + hosts.string() + ".");
                }
            }

            write_file_if_missing(etc / "locale.conf", "LANG=" + locale + "\n");
            write_file_if_missing(etc / "vconsole.conf", "KEYMAP=" + keymap + "\n");
            write_file_if_missing(
                etc / "os-release",
                "NAME=" + os_release_quoted(plan.distro_name) + "\n" +
                    "ID=" + release_id(plan.distro_name) + "\n" +
                    "PRETTY_NAME=" +
                    os_release_quoted(plan.distro_name + " (" + plan.profile + ")") + "\n");
            write_file_if_missing(
                etc / "lsb-release",
                "DISTRIB_ID=" + os_release_quoted(plan.distro_name) + "\n" +
                    "DISTRIB_RELEASE=\"rolling\"\n" +
                    "DISTRIB_CODENAME=" + os_release_quoted(plan.profile) + "\n" +
                    "DISTRIB_DESCRIPTION=" +
                    os_release_quoted(plan.distro_name + " (" + plan.profile + ")") + "\n");
            write_file_if_missing(
                etc / "shells",
                "/bin/sh\n"
                "/bin/bash\n");
            write_file_if_missing(
                etc / "inputrc",
                "set bell-style none\n"
                "set meta-flag on\n"
                "set input-meta on\n"
                "set convert-meta off\n"
                "set output-meta on\n"
                "set completion-ignore-case on\n");
            write_file_if_missing(
                etc / "fstab",
                "# file system  mount-point  type     options                 dump fsck\n" +
                    fstab_field(root_device) + "  /         " +
                    fstab_field(root_fstype) + "  defaults                1    1\n" +
                    "proc            /proc        proc     nosuid,noexec,nodev     0    0\n"
                    "sysfs           /sys         sysfs    nosuid,noexec,nodev     0    0\n"
                    "devpts          /dev/pts     devpts   gid=5,mode=620          0    0\n"
                    "tmpfs           /run         tmpfs    defaults                0    0\n"
                    "devtmpfs        /dev         devtmpfs mode=0755,nosuid        0    0\n");

            const std::filesystem::path localtime = etc / "localtime";
            if (!has_path_entry(localtime) && std::filesystem::exists(zoneinfo))
            {
                std::filesystem::create_directories(etc);
                std::filesystem::create_symlink(
                    std::filesystem::path("/usr/share/zoneinfo") / timezone_relative,
                    localtime);
            }
            apply_systemd_network_overrides(rootfs, plan);
        }

        bool is_kernel_node(const core::PackageNode &node)
        {
            return node.xml_id == "ch-bootable-kernel" ||
                   node.node_id == "ch-bootable-kernel" ||
                   node.node_id.ends_with(":ch-bootable-kernel");
        }

        bool is_make_command(std::string_view command)
        {
            const size_t first = command.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos)
                return false;
            const std::string_view trimmed = command.substr(first);
            return trimmed.starts_with("make") &&
                   (trimmed.size() == 4 ||
                    std::isspace(static_cast<unsigned char>(trimmed[4])));
        }

        /// @brief Converts a tar member name or chroot path to an absolute rootfs key.
        ///
        /// @param path Archive member path or in-chroot path.
        /// @return Normalized absolute rootfs path, or empty for an unsafe traversal.
        /// @throws None.
        std::string normalize_archive_path(std::string_view path)
        {
            if (path.empty())
                return {};
            std::filesystem::path normalized(path);
            if (normalized.is_absolute())
                normalized = normalized.relative_path();
            normalized = normalized.lexically_normal();
            if (normalized == ".")
                return "/";
            for (const std::filesystem::path &component : normalized)
            {
                if (component == "..")
                    return {};
            }
            std::string normalized_string = normalized.generic_string();
            while (!normalized_string.empty() &&
                   normalized_string.back() == '/')
                normalized_string.pop_back();
            if (normalized_string.empty() || normalized_string == ".")
                return "/";
            return "/" + normalized_string;
        }

        /// @brief Identifies ownership map paths that must not enter the rootfs artifact.
        ///
        /// @param path Normalized absolute in-chroot path.
        /// @return True for source and temporary trees.
        /// @throws None.
        bool is_excluded_ownership_path(std::string_view path)
        {
            return path == "/sources" || path.starts_with("/sources/") ||
                   path == "/tmp" || path.starts_with("/tmp/");
        }

        /// @brief Parses an unsigned decimal account ID without accepting trailing text.
        ///
        /// @param text Decimal ID field.
        /// @param value Destination for the parsed ID.
        /// @return True when the complete field is a valid unsigned integer.
        /// @throws None.
        bool parse_decimal_id(std::string_view text, std::uint64_t &value)
        {
            if (text.empty())
                return false;
            const auto result =
                std::from_chars(text.data(), text.data() + text.size(), value);
            return result.ec == std::errc{} &&
                   result.ptr == text.data() + text.size();
        }

        /// @brief Loads the last valid UID/GID entry for each existing rootfs path.
        ///
        /// @param ownership_log TSV file emitted by the sandbox ownership shim.
        /// @param rootfs Target root filesystem used to filter stale entries.
        /// @return Ownership entries keyed by normalized in-chroot path.
        /// @throws std::runtime_error If a map row is malformed or cannot be read.
        std::map<std::string, ArchiveOwnership> load_ownership_map(
            const std::filesystem::path &ownership_log,
            const std::filesystem::path &rootfs)
        {
            std::map<std::string, ArchiveOwnership> ownership;
            std::error_code status_error;
            const std::filesystem::file_status log_status =
                std::filesystem::symlink_status(ownership_log, status_error);
            if (status_error == std::errc::no_such_file_or_directory ||
                log_status.type() == std::filesystem::file_type::not_found)
                return ownership;
            if (status_error)
                throw std::runtime_error(
                    "Unable to inspect ownership map " + ownership_log.string() +
                    ": " + status_error.message());
            if (!std::filesystem::is_regular_file(log_status))
                throw std::runtime_error(
                    "Ownership map is not a regular file: " +
                    ownership_log.string());

            std::ifstream input(ownership_log);
            if (!input)
                throw std::runtime_error(
                    "Unable to read ownership map " + ownership_log.string());
            const std::filesystem::path canonical_rootfs =
                std::filesystem::weakly_canonical(rootfs);
            std::string line;
            std::size_t line_number = 0;
            while (std::getline(input, line))
            {
                ++line_number;
                const std::size_t uid_separator = line.find('\t');
                const std::size_t gid_separator =
                    uid_separator == std::string::npos
                        ? std::string::npos
                        : line.find('\t', uid_separator + 1);
                if (uid_separator == std::string::npos ||
                    gid_separator == std::string::npos ||
                    line.find('\t', gid_separator + 1) != std::string::npos)
                    throw std::runtime_error(
                        "Malformed ownership map row " +
                        std::to_string(line_number) + ".");

                ArchiveOwnership entry;
                if (!parse_decimal_id(
                        std::string_view(line).substr(
                            uid_separator + 1,
                            gid_separator - uid_separator - 1),
                        entry.uid) ||
                    !parse_decimal_id(
                        std::string_view(line).substr(gid_separator + 1),
                        entry.gid))
                    throw std::runtime_error(
                        "Invalid numeric ID in ownership map row " +
                        std::to_string(line_number) + ".");

                const std::string path =
                    normalize_archive_path(std::string_view(line).substr(
                        0, uid_separator));
                if (path.empty() || is_excluded_ownership_path(path))
                    continue;
                const std::filesystem::path relative_path =
                    std::filesystem::path(path).relative_path();
                const std::filesystem::path target = rootfs / relative_path;
                std::error_code target_error;
                const std::filesystem::file_status target_status =
                    std::filesystem::symlink_status(target, target_error);
                if (target_error == std::errc::no_such_file_or_directory ||
                    target_status.type() == std::filesystem::file_type::not_found)
                    continue;
                if (target_error)
                    throw std::runtime_error(
                        "Unable to inspect ownership target " + target.string() +
                        ": " + target_error.message());
                if (!std::filesystem::exists(target_status) &&
                    !std::filesystem::is_symlink(target_status))
                    continue;

                std::error_code parent_error;
                const std::filesystem::path canonical_parent =
                    std::filesystem::weakly_canonical(
                        target.parent_path(), parent_error);
                if (parent_error)
                    continue;
                const std::filesystem::path relative_parent =
                    canonical_parent.lexically_relative(canonical_rootfs);
                if (relative_parent.empty() ||
                    *relative_parent.begin() == "..")
                    continue;
                ownership.insert_or_assign(path, entry);
            }
            if (input.bad())
                throw std::runtime_error(
                    "Failed while reading ownership map " +
                    ownership_log.string());
            return ownership;
        }

        /// @brief Packages rootfs and rewrites archive owners from the rootless ownership map.
        ///
        /// @param plan Build metadata embedded in the resulting archive.
        /// @param rootfs Target root filesystem to package.
        /// @param output_file Destination compressed tar archive.
        /// @param ownership_log TSV map emitted by root-context sandbox commands.
        /// @return None.
        /// @throws std::runtime_error If tar creation, ownership rewriting, or compression fails.
        void export_rootfs(const core::BuildPlan &plan,
                           const std::filesystem::path &rootfs,
                           const std::filesystem::path &output_file,
                           const std::filesystem::path &ownership_log)
        {
            namespace fs = std::filesystem;
            fs::create_directories(output_file.parent_path());
            const fs::path canonical_rootfs = fs::weakly_canonical(rootfs);
            const fs::path canonical_output = fs::weakly_canonical(output_file);
            const fs::path relative_output = canonical_output.lexically_relative(canonical_rootfs);
            if (relative_output.empty() || *relative_output.begin() != "..")
                throw std::runtime_error("Artifact output must be outside the target root filesystem.");

            const std::map<std::string, ArchiveOwnership> ownership =
                load_ownership_map(ownership_log, rootfs);
            const ArchiveAccountNames account_names =
                load_archive_account_names(rootfs);

            const fs::path staging_dir =
                output_file.parent_path() /
                (".alfs-output-" + std::to_string(static_cast<long long>(getpid())));
            if (fs::exists(staging_dir))
                throw std::runtime_error("Temporary output path already exists: " + staging_dir.string());
            if (mkdir(staging_dir.c_str(), S_IRWXU) != 0)
                throw std::runtime_error("Unable to create temporary output directory: " +
                                         std::string(std::strerror(errno)));
            const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
            const nlohmann::json metadata = {
                {"schema_version", plan.schema_version},
                {"distribution", plan.distro_name},
                {"profile", plan.profile},
                {"target_arch", plan.target_arch},
                {"book_revisions", plan.book_revisions}};
            std::ofstream metadata_file(metadata_path);
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Unable to create build metadata for the artifact.");
            }
            metadata_file << metadata.dump(2) << '\n';
            metadata_file.close();
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Failed while writing build metadata for the artifact.");
            }

            const fs::path temporary_file = staging_dir / "rootfs.tar.zst";
            const fs::path raw_tar_file = staging_dir / "rootfs.tar";
            const fs::path rewritten_tar_file =
                staging_dir / "rootfs-owned.tar";

            const int rc = run_command({
                "tar", "--format=posix", "--numeric-owner", "--owner=0",
                "--group=0", "--xattrs", "--acls",
                "--exclude=./sources", "--exclude=./var/lib/alfs/lock",
                "--exclude=./var/lib/alfs/overlay",
                "-cpf", raw_tar_file.string(),
                "-C", rootfs.string(), ".",
                "-C", staging_dir.string(), "ALFS-BUILD.json"});
            if (rc != 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Failed to create root filesystem archive (tar exit code " +
                                         std::to_string(rc) + ").");
            }
            try
            {
                rewrite_tar_ownership(
                    raw_tar_file, rewritten_tar_file, ownership, account_names);
            }
            catch (...)
            {
                std::error_code cleanup_error;
                fs::remove_all(staging_dir, cleanup_error);
                throw;
            }
            const int compression_rc = run_command({
                "zstd", "-q", "-f", "-o", temporary_file.string(),
                rewritten_tar_file.string()});
            if (compression_rc != 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error(
                    "Failed to compress the root filesystem archive (zstd exit code " +
                    std::to_string(compression_rc) + ").");
            }
            if (!fs::is_regular_file(temporary_file) || fs::file_size(temporary_file) == 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Root filesystem archive was not created correctly.");
            }
            std::error_code ec;
            fs::rename(temporary_file, output_file, ec);
            if (ec)
            {
                std::error_code cleanup_error;
                fs::remove_all(staging_dir, cleanup_error);
                throw std::runtime_error("Unable to move completed archive into place: " + ec.message());
            }
            fs::remove_all(staging_dir, ec);
            if (ec)
                throw std::runtime_error("Archive was created, but temporary output cleanup failed: " +
                                         ec.message());
        }

        /// @brief Verifies, restores, or downloads only the artifacts needed by one package.
        ///
        /// Existing files are checksum-verified, verified `source_cache_dir` entries are
        /// copied in before the persistent download cache is consulted, and remaining
        /// artifacts are fetched concurrently. Each download tries mirror prefixes from
        /// `BuildOptions::mirrors` first and falls back to the recorded upstream URL.
        ///
        /// @param node Package whose source artifacts must be prepared before sandbox execution.
        /// @param options Normalized source, cache, and mirror settings for this build.
        /// @return None.
        /// @throws std::runtime_error If filenames are unsafe, checksums fail, or source
        /// preparation fails.
        void prepare_node_artifacts(
            const core::PackageNode &node,
            const BuildOptions &options)
        {
            std::map<std::string, std::vector<const core::SourceArtifact *>>
                artifact_references;
            for (const core::SourceArtifact &artifact : node.artifacts)
            {
                if (artifact.filename.empty())
                {
                    continue;
                }
                if (artifact.filename.find("..") != std::string::npos ||
                    artifact.filename.find('/') != std::string::npos)
                {
                    throw std::runtime_error(
                        "Unsafe source artifact filename: " + artifact.filename);
                }
                artifact_references[artifact.filename].push_back(&artifact);
            }

            std::vector<std::string> missing_artifacts;
            for (const auto &[filename, references] : artifact_references)
            {
                const std::filesystem::path destination = options.sources_dir / filename;
                if (std::filesystem::exists(destination))
                {
                    if (!std::filesystem::is_regular_file(destination))
                    {
                        throw std::runtime_error(
                            "Source artifact is not a regular file: " +
                            destination.string());
                    }
                    for (const core::SourceArtifact *artifact : references)
                    {
                        verify_artifact_checksum(*artifact, destination);
                    }
                    continue;
                }

                if (!options.source_cache_dir.empty())
                {
                    const std::filesystem::path prefetched_path =
                        options.source_cache_dir / filename;
                    std::error_code prefetched_error;
                    const bool prefetched_exists =
                        std::filesystem::is_regular_file(
                            prefetched_path, prefetched_error) &&
                        !prefetched_error;
                    if (prefetched_exists)
                    {
                        std::string invalid_reason;
                        try
                        {
                            for (const core::SourceArtifact *artifact : references)
                            {
                                verify_artifact_checksum(*artifact, prefetched_path);
                            }
                        }
                        catch (const std::runtime_error &error)
                        {
                            invalid_reason = error.what();
                        }

                        if (invalid_reason.empty())
                        {
                            copy_file_atomically(
                                prefetched_path, destination,
                                destination.string() + ".part");
                            std::cout << "[CACHE] Using prefetched " << filename
                                      << '\n' << std::flush;
                            continue;
                        }
                        std::cout << "[CACHE] Ignoring checksum-invalid prefetched "
                                  << filename << " (" << invalid_reason << ")\n"
                                  << std::flush;
                    }
                }

                if (!options.cache_dir.empty())
                {
                    const std::filesystem::path cache_path =
                        options.cache_dir / filename;
                    std::error_code cache_status_error;
                    const auto cache_status =
                        std::filesystem::symlink_status(cache_path, cache_status_error);
                    if (cache_status_error &&
                        cache_status_error != std::errc::no_such_file_or_directory)
                    {
                        throw std::runtime_error(
                            "Unable to inspect cached source " + cache_path.string() +
                            ": " + cache_status_error.message());
                    }

                    const bool cache_entry_exists =
                        !cache_status_error &&
                        cache_status.type() != std::filesystem::file_type::not_found;
                    if (cache_entry_exists)
                    {
                        std::string invalid_reason;
                        std::error_code regular_file_error;
                        if (!std::filesystem::is_regular_file(
                                cache_path, regular_file_error))
                        {
                            invalid_reason = regular_file_error
                                                 ? regular_file_error.message()
                                                 : "cached entry is not a regular file";
                        }
                        else
                        {
                            try
                            {
                                for (const core::SourceArtifact *artifact : references)
                                {
                                    verify_artifact_checksum(*artifact, cache_path);
                                }
                            }
                            catch (const std::runtime_error &error)
                            {
                                invalid_reason = error.what();
                            }
                        }

                        if (!invalid_reason.empty())
                        {
                            std::error_code remove_error;
                            std::filesystem::remove_all(cache_path, remove_error);
                            if (remove_error)
                            {
                                throw std::runtime_error(
                                    "Unable to remove invalid cached source " +
                                    cache_path.string() + ": " + remove_error.message());
                            }
                            std::cout << "[CACHE] Invalid cached " << filename << " ("
                                      << invalid_reason << "); downloading fresh\n"
                                      << std::flush;
                        }
                        else
                        {
                            copy_file_atomically(
                                cache_path, destination,
                                destination.string() + ".part");
                            std::cout << "[CACHE] Using cached " << filename << "\n"
                                      << std::flush;
                            continue;
                        }
                    }
                }

                const auto source_reference = std::find_if(
                    references.begin(), references.end(),
                    [](const core::SourceArtifact *artifact)
                    {
                        return !artifact->url.empty();
                    });
                if (source_reference == references.end())
                {
                    throw std::runtime_error(
                        "Missing source file with no download URL: " + filename);
                }

                missing_artifacts.push_back(filename);
                const std::filesystem::path part_path =
                    destination.string() + ".part";
                std::error_code remove_error;
                std::filesystem::remove(part_path, remove_error);
                if (remove_error)
                {
                    throw std::runtime_error(
                        "Unable to remove stale download " + part_path.string() +
                        ": " + remove_error.message());
                }
            }

            if (missing_artifacts.empty())
            {
                return;
            }

            ensure_curl_initialized();
            std::atomic_size_t next_artifact{0};
            std::atomic_size_t completed_count{0};
            std::mutex download_output_mutex;
            std::mutex failure_mutex;
            std::exception_ptr download_failure;
            const size_t worker_count =
                std::min<size_t>(4, missing_artifacts.size());
            std::vector<std::thread> workers;
            workers.reserve(worker_count);
            for (size_t worker_index = 0; worker_index < worker_count; ++worker_index)
            {
                workers.emplace_back([&]
                {
                    while (true)
                    {
                        {
                            std::lock_guard lock(failure_mutex);
                            if (download_failure)
                            {
                                return;
                            }
                        }
                        const size_t index = next_artifact.fetch_add(1);
                        if (index >= missing_artifacts.size())
                        {
                            return;
                        }

                        const std::string &filename = missing_artifacts[index];
                        const auto &references = artifact_references.at(filename);
                        const auto source_reference = std::find_if(
                            references.begin(), references.end(),
                            [](const core::SourceArtifact *artifact)
                            {
                                return !artifact->url.empty();
                            });
                        const std::filesystem::path destination =
                            options.sources_dir / filename;
                        const std::filesystem::path part_path =
                            destination.string() + ".part";
                        try
                        {
                            if (source_reference == references.end())
                            {
                                throw std::runtime_error(
                                    "Missing source file with no download URL: " +
                                    filename);
                            }
                            const std::vector<std::string> candidate_urls =
                                resolve_artifact_urls(
                                    (*source_reference)->url, options.mirrors);
                            std::string last_candidate_error;
                            bool downloaded_any_candidate = false;
                            for (const std::string &candidate_url : candidate_urls)
                            {
                                try
                                {
                                    download_artifact(
                                        node, **source_reference, candidate_url,
                                        part_path, download_output_mutex,
                                        completed_count, missing_artifacts.size());
                                    downloaded_any_candidate = true;
                                    break;
                                }
                                catch (const std::runtime_error &candidate_error)
                                {
                                    last_candidate_error = candidate_error.what();
                                    std::error_code remove_error;
                                    std::filesystem::remove(part_path, remove_error);
                                    if (candidate_url != candidate_urls.back())
                                    {
                                        std::lock_guard lock(download_output_mutex);
                                        std::cout << "[FETCH] Mirror failed for "
                                                  << filename
                                                  << "; retrying upstream URL\n"
                                                  << std::flush;
                                    }
                                }
                            }
                            if (!downloaded_any_candidate)
                            {
                                throw std::runtime_error(
                                    last_candidate_error.empty()
                                        ? "Unable to download " + filename + "."
                                        : last_candidate_error);
                            }
                            if (!std::filesystem::is_regular_file(part_path))
                            {
                                throw std::runtime_error(
                                    "Download did not produce a regular source file: " +
                                    part_path.string());
                            }
                            for (const core::SourceArtifact *artifact : references)
                            {
                                verify_artifact_checksum(*artifact, part_path);
                            }
                            if (!options.cache_dir.empty())
                            {
                                const std::filesystem::path cache_path =
                                    options.cache_dir / filename;
                                copy_file_atomically(
                                    part_path, cache_path,
                                    unique_cache_temporary_path(cache_path));
                            }
                            std::error_code rename_error;
                            std::filesystem::rename(
                                part_path, destination, rename_error);
                            if (rename_error)
                            {
                                throw std::runtime_error(
                                    "Unable to place downloaded source " + filename +
                                    ": " + rename_error.message());
                            }
                        }
                        catch (...)
                        {
                            std::error_code remove_error;
                            std::filesystem::remove(part_path, remove_error);
                            std::lock_guard lock(failure_mutex);
                            if (!download_failure)
                            {
                                download_failure = std::current_exception();
                            }
                            return;
                        }
                    }
                });
            }
            for (std::thread &worker : workers)
            {
                worker.join();
            }

            if (download_failure)
            {
                for (const std::string &filename : missing_artifacts)
                {
                    std::error_code remove_error;
                    std::filesystem::remove(
                        options.sources_dir / (filename + ".part"), remove_error);
                }
                std::rethrow_exception(download_failure);
            }
        }
    } // namespace

    namespace
    {
        /// @brief Removes temporary step-environment state files on scope exit.
        class ScopedEnvStateFile
        {
        public:
            /// @brief Stores and clears any stale temporary step-environment state files.
            ///
            /// @param path Host-side path of the temporary environment state file.
            /// @throws None.
            explicit ScopedEnvStateFile(std::filesystem::path path)
                : path_(std::move(path))
            {
                std::error_code error;
                std::filesystem::remove(path_, error);
            }

            /// @brief Removes temporary environment state files if they exist.
            ///
            /// @throws None.
            ~ScopedEnvStateFile()
            {
                std::error_code error;
                std::filesystem::remove(path_, error);
            }

            ScopedEnvStateFile(const ScopedEnvStateFile &) = delete;
            ScopedEnvStateFile &operator=(const ScopedEnvStateFile &) = delete;
            ScopedEnvStateFile(ScopedEnvStateFile &&) = delete;
            ScopedEnvStateFile &operator=(ScopedEnvStateFile &&) = delete;

        private:
            std::filesystem::path path_;
        };
    } // namespace

    /// @brief Normalizes build paths and initializes the sandbox.
    ///
    /// @param opts Build paths and execution options; relative paths become absolute.
    /// @throws std::filesystem::filesystem_error If path normalization fails.
    Executor::Executor(BuildOptions opts)
        : opts_(normalize_build_options(std::move(opts))),
          jail_(opts_.rootfs_dir,
                opts_.target_mode == TargetMode::Live
                    ? std::filesystem::path{}
                    : opts_.log_dir / "ownership-map.tsv",
                opts_.sources_dir,
                opts_.target_mode == TargetMode::Live)
    {
    }

    /// @brief Checks once whether package writes can be captured in overlays.
    ///
    /// @details Runs a tiny chroot command on the real layer layout and checks
    /// that its write lands in the upper layer, not in the rootfs. Needs
    /// bubblewrap 0.10+ (--overlay) and, for staged rootless builds, a kernel
    /// that allows overlay mounts in user namespaces (5.11+).
    ///
    /// @param submounts Separately layered in-root mount points.
    /// @return True when overlay tracking works.
    /// @throws std::runtime_error When the overlay method was requested
    ///         explicitly but does not work.
    bool Executor::overlay_tracking_available(const std::vector<std::string> &submounts)
    {
        if (overlay_supported_)
            return *overlay_supported_;
        OverlayStaging probe(overlay_staging_directory(opts_.rootfs_dir, "alfs:overlay-probe"),
                             opts_.rootfs_dir, submounts);
        const std::filesystem::path probe_file = ".alfs-overlay-probe";
        bool supported = false;
        std::string reason;
        try
        {
            probe.discard();
            probe.reset_layers();
            jail_.set_overlay_mounts(probe.mounts());
            std::filesystem::create_directories(opts_.log_dir);
            const std::filesystem::path probe_log = opts_.log_dir / "overlay-probe.log";
            {
                std::ofstream truncate_log(probe_log, std::ios::trunc);
            }
            const int rc = jail_.run_in_context(
                core::ExecContext::ChrootRoot, "echo probe > /" + probe_file.string(), {},
                std::filesystem::path("/"), "", probe_log);
            jail_.set_overlay_mounts({});
            std::error_code error;
            const bool captured = std::filesystem::exists(
                probe.mounts().front().upper / probe_file, error);
            const bool leaked = std::filesystem::exists(opts_.rootfs_dir / probe_file, error);
            supported = rc == 0 && captured && !leaked;
            if (rc != 0)
                reason = "sandbox exit code " + std::to_string(rc) + ", see " +
                         probe_log.string();
            else if (!captured || leaked)
                reason = "the write did not land in the overlay";
            if (leaked)
                std::filesystem::remove(opts_.rootfs_dir / probe_file, error);
        }
        catch (const std::exception &error)
        {
            jail_.set_overlay_mounts({});
            reason = error.what();
        }
        try
        {
            probe.discard();
        }
        catch (const std::exception &)
        {
        }
        if (!supported && opts_.tracking_method == TrackingMethod::Overlay)
            throw std::runtime_error("Overlay file tracking is unavailable: " + reason);
        if (supported)
            std::cout << "[TRACK] Capturing package installs in overlays\n";
        else
            std::cerr << "[WARN] Overlay file tracking is unavailable (" << reason
                      << "); comparing rootfs snapshots instead.\n";
        overlay_supported_ = supported;
        return supported;
    }

    /// @brief Executes a validated plan, preparing sources per package, and exporting rootfs.
    ///
    /// @param plan Build plan to execute.
    /// @return True when all required commands and artifact export succeed.
    /// @throws std::runtime_error If plan validation or a required filesystem operation fails.
    bool Executor::execute_plan(const core::BuildPlan &plan)
    {
        if (!opts_.break_at.empty() &&
            std::find(plan.execution_order.begin(), plan.execution_order.end(),
                      opts_.break_at) == plan.execution_order.end())
        {
            throw std::runtime_error(
                "Breakpoint node '" + opts_.break_at + "' was not found in the build plan.");
        }
        if (opts_.target_mode == TargetMode::Staged &&
            is_host_root_directory(opts_.rootfs_dir))
            throw std::runtime_error(
                "Refusing to use the running system's / as a staged target; use live mode.");
        if (opts_.target_mode == TargetMode::Live)
        {
            if (!is_host_root_directory(opts_.rootfs_dir))
                throw std::runtime_error("Live mode only works on the running system (/).");
            if (!opts_.skip_setup)
                throw std::runtime_error(
                    "Live mode installs add-on packages only; the base setup cannot run on /.");
            if (std::any_of(plan.execution_order.begin(), plan.execution_order.end(),
                            [&](const std::string &node_id)
                            {
                                const auto node = plan.nodes.find(node_id);
                                return node != plan.nodes.end() &&
                                       node->second.context ==
                                           core::ExecContext::HostCrossUser;
                            }))
                throw std::runtime_error(
                    "Live mode cannot run cross-toolchain (host) packages.");
            // A live system is not archived, and stripping every binary of
            // the running system in place is not something to do implicitly.
            opts_.no_export = true;
            opts_.save_temp_system = false;
            if (opts_.strip_binaries)
            {
                std::cerr << "[WARN] --strip is ignored in live mode.\n";
                opts_.strip_binaries = false;
            }
        }
        if (opts_.package_format != PackageFormat::None && !opts_.track_files)
            throw std::runtime_error(
                "Binary package export requires track_files to be enabled.");
        if (!core::is_supported_profile(plan.profile))
            throw std::runtime_error("Build plan contains unsupported profile '" + plan.profile + "'.");
        const std::string expected_host_book =
            core::profile_uses_mlfs_base(plan.profile) ? "mlfs" : "lfs";
        if (plan.host_requirements_book != expected_host_book ||
            plan.host_requirements_script.empty())
            throw std::runtime_error(
                "Build plan is missing the profile-matched host requirements script; regenerate the plan.");

        std::optional<std::filesystem::path> configured_kernel;
        if (!plan.system.kernel_config.empty())
        {
            configured_kernel = std::filesystem::absolute(plan.system.kernel_config)
                                    .lexically_normal();
            if (!std::filesystem::is_regular_file(*configured_kernel))
                throw std::runtime_error(
                    "Configured kernel .config file does not exist or is not a regular file: " +
                    configured_kernel->string());
        }

        BuildCheckpoint progress;
        const auto checkpoint_path = opts_.log_dir / "build-state.json";
        if (opts_.resume)
        {
            progress = load_build_checkpoint(
                checkpoint_path, opts_.rootfs_dir, opts_.sources_dir, plan);
        }
        if (opts_.skip_setup)
        {
            progress.host_requirements_passed = true;
            progress.bootstrap_completed = true;
            progress.chroot_setup_completed = true;
        }
        InstalledDatabase installed_database;
        if (!opts_.dry_run)
        {
            installed_database = load_installed_database(opts_.rootfs_dir);
            if (const std::size_t migrated =
                    migrate_legacy_manifests(opts_.rootfs_dir, opts_.log_dir))
                std::cout << "[MIGRATE] Moved " << migrated
                          << " package manifests into "
                          << manifest_store_directory(opts_.rootfs_dir).string() << '\n';
        }
        const SnapshotScope snapshot_scope =
            snapshot_scope_for(opts_.target_mode == TargetMode::Live);
        // Separately mounted system trees below the rootfs get overlays too.
        std::vector<std::string> overlay_submounts;
        if (!opts_.dry_run && opts_.track_files &&
            opts_.tracking_method != TrackingMethod::Snapshot)
        {
            std::ifstream mountinfo_stream("/proc/self/mountinfo");
            const std::string mountinfo((std::istreambuf_iterator<char>(mountinfo_stream)),
                                        std::istreambuf_iterator<char>());
            std::error_code canonical_error;
            const std::filesystem::path canonical_rootfs =
                std::filesystem::weakly_canonical(opts_.rootfs_dir, canonical_error);
            overlay_submounts = overlay_submount_points(
                canonical_error ? opts_.rootfs_dir : canonical_rootfs,
                opts_.sources_dir, mountinfo);
        }
        const OptimizationPolicy optimization_policy(opts_);
        const std::string effective_test_level =
            opts_.test_level == "none" && opts_.run_tests
                ? "all"
                : opts_.test_level;

        if (opts_.skip_setup)
        {
            std::cout << "[SKIP] Initial setup for existing target system\n";
        }
        else if (progress.host_requirements_passed)
        {
            std::cout << "[SKIP]  Host requirements check already passed\n";
        }
        else
        {
            std::cout << "[CHECK] Running " << plan.host_requirements_book
                      << " host requirements script\n";
            const auto result =
                alfs::parser::HostRequirements::run_script(plan.host_requirements_script);
            std::cout << result.output;
            if (!result.passed)
            {
                std::cerr << "[ERROR] Host requirements check failed; build cannot continue\n";
                return false;
            }
            progress.host_requirements_passed = true;
        }

        if (opts_.dry_run && !opts_.skip_setup)
        {
            for (const std::string &command : plan.bootstrap_layout_commands)
                std::cout << "[DRY-RUN BOOTSTRAP] " << command << "\n";
        }

        if (!opts_.dry_run)
        {
            std::filesystem::create_directories(opts_.rootfs_dir);
            std::filesystem::create_directories(opts_.sources_dir);
            std::filesystem::create_directories(opts_.log_dir);
            std::filesystem::create_directories(opts_.log_dir / "packages");
            if (!opts_.cache_dir.empty())
            {
                std::filesystem::create_directories(opts_.cache_dir);
            }
            save_build_progress(checkpoint_path, opts_.rootfs_dir, opts_.sources_dir,
                                plan, progress);

            if (!progress.bootstrap_completed)
            {
                if (chmod(opts_.sources_dir.c_str(),
                          S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX) != 0)
                    throw std::runtime_error(
                        "Unable to set writable sticky permissions on " +
                        opts_.sources_dir.string() + ": " + std::strerror(errno));

                for (const std::string &command : plan.bootstrap_layout_commands)
                {
                    std::cout << "[BOOTSTRAP] " << command << "\n";
                    const int rc = jail_.run_in_context(
                        core::ExecContext::HostCrossUser, command, {},
                        opts_.rootfs_dir, plan.host_cross_env_script);
                    if (rc != 0)
                    {
                        std::cerr << "[ERROR] Chapter 4 directory setup failed with exit code "
                                  << rc << "\n";
                        return false;
                    }
                }
                progress.bootstrap_completed = true;
                save_build_progress(checkpoint_path, opts_.rootfs_dir,
                                    opts_.sources_dir, plan, progress);
            }
        }

        bool dry_run_chroot_setup_logged = false;
        std::set<std::string> rebuilt_nodes;
        for (size_t node_index = 0; node_index < plan.execution_order.size(); ++node_index)
        {
            const auto &node_id = plan.execution_order[node_index];
            if (!opts_.break_at.empty() && node_id == opts_.break_at)
            {
                if (opts_.dry_run)
                {
                    std::cout << "[DRY-RUN BREAK] Stopping before " << node_id << '\n';
                }
                else
                {
                    save_build_progress(checkpoint_path, opts_.rootfs_dir,
                                        opts_.sources_dir, plan, progress);
                    std::cout << "[BREAK] Stopping before " << node_id
                              << " as requested\n";
                }
                return true;
            }
            const auto &node = plan.nodes.at(node_id);
            const std::optional<core::PackageNode> optimized_node =
                optimization_policy.apply(node);
            const core::PackageNode &effective_node =
                optimized_node ? *optimized_node : node;
            const bool run_tests_for_node = should_run_tests_for_node(
                effective_node, effective_test_level);
            const bool kernel_node = is_kernel_node(node);

            if (node.context != core::ExecContext::HostCrossUser)
            {
                if (opts_.dry_run)
                {
                    if (!opts_.skip_setup && !dry_run_chroot_setup_logged)
                    {
                        for (const std::string &command : plan.chroot_setup_commands)
                            std::cout << "[DRY-RUN CHROOT-SETUP] " << command << "\n";
                        dry_run_chroot_setup_logged = true;
                    }
                }
                else if (!progress.chroot_setup_completed)
                {
                    for (const std::string &command : plan.chroot_setup_commands)
                    {
                        const int rc = jail_.run_in_context(
                            core::ExecContext::ChrootRoot, command, {},
                            std::filesystem::path("/"));
                        if (rc != 0)
                        {
                            std::cerr << "[ERROR] Chapter 7 chroot setup failed with exit code "
                                      << rc << "\n";
                            return false;
                        }
                    }
                    progress.chroot_setup_completed = true;
                    save_build_progress(checkpoint_path, opts_.rootfs_dir,
                                        opts_.sources_dir, plan, progress);
                }

                if (opts_.save_temp_system && !progress.temp_system_saved)
                {
                    if (opts_.dry_run)
                    {
                        std::cout << "[DRY-RUN SNAPSHOT] Saving temporary system archive to "
                                  << opts_.temp_system_output << '\n';
                        progress.temp_system_saved = true;
                    }
                    else
                    {
                        std::cout << "[SNAPSHOT] Saving temporary system archive to "
                                  << opts_.temp_system_output << "...\n";
                        export_rootfs(
                            plan, opts_.rootfs_dir, opts_.temp_system_output,
                            opts_.log_dir / "ownership-map.tsv");
                        progress.temp_system_saved = true;
                        save_build_progress(
                            checkpoint_path, opts_.rootfs_dir,
                            opts_.sources_dir, plan, progress);
                    }
                }
            }

            if (kernel_node)
            {
                if (opts_.dry_run)
                {
                    if (!progress.system_config_completed)
                        std::cout << "[DRY-RUN SYSTEM-CONFIG] Prepare Chapter 9-10 files in "
                                  << opts_.rootfs_dir << "\n";
                }
                else if (!progress.system_config_completed)
                {
                    write_system_configuration(opts_.rootfs_dir, plan);
                    progress.system_config_completed = true;
                    save_build_progress(checkpoint_path, opts_.rootfs_dir,
                                        opts_.sources_dir, plan, progress);
                }
            }

            const auto saved_node = progress.packages.find(node_id);
            const bool has_saved_node = saved_node != progress.packages.end();
            const nlohmann::json previous_state =
                has_saved_node ? saved_node.value() : nlohmann::json::object();
            const bool dependency_rebuilt = opts_.cascade_rebuild &&
                std::any_of(
                    node.resolved_dependencies.begin(), node.resolved_dependencies.end(),
                    [&](const std::string &dependency)
                    { return rebuilt_nodes.contains(dependency); });
            const bool run_tests_enabled = has_saved_node &&
                !previous_state.value("run_tests", false) && run_tests_for_node;
            const bool force_reinstall = std::find(
                opts_.reinstall_packages.begin(), opts_.reinstall_packages.end(),
                node_id) != opts_.reinstall_packages.end();
            const std::string effective_env_preamble =
                node.env_preamble.empty() ? plan.host_cross_env_script : node.env_preamble;
            const std::string inherited_env =
                node.context == core::ExecContext::HostCrossUser
                    ? effective_env_preamble
                    : std::string{};
            const std::string node_hash =
                effective_node.compute_node_hash(inherited_env);
            const bool unchanged_completed = has_saved_node &&
                previous_state.value("status", std::string{}) == "completed" &&
                previous_state.value("node_hash", std::string{}) == node_hash &&
                previous_state.value("run_tests", false) == run_tests_for_node;

            if (opts_.resume && unchanged_completed && !dependency_rebuilt &&
                !force_reinstall)
            {
                std::cout << "[SKIP]  " << node.node_id << " already completed\n";
                if (!opts_.dry_run)
                {
                    record_installed_package(
                        opts_.rootfs_dir, installed_database, plan, effective_node,
                        node_hash, opts_.explicit_install_packages, true);
                }
                continue;
            }

            rebuilt_nodes.insert(node_id);
            const bool has_package_units = std::any_of(
                node.steps.begin(), node.steps.end(),
                [](const core::BuildStep &step)
                { return step.resume_unit.starts_with("package:"); });
            // Grouped pages (package:<member> units) unpack every member
            // themselves inside their loop (tar -xf $package / $file /
            // $longpackage, ...), so no single primary archive is extracted.
            const bool self_extracting_package_group = has_package_units;
            const bool has_resume_units = std::any_of(
                node.steps.begin(), node.steps.end(),
                [](const core::BuildStep &step)
                { return !step.resume_unit.empty(); });
            const std::string build_label = has_saved_node ? "REBUILD" : "BUILD";
            std::cout << "[" << build_label << "] " << node.node_id
                      << " (" << node.name << ")\n";

            nlohmann::json node_state = previous_state;
            if (!node_state.is_object())
                node_state = nlohmann::json::object();
            if (!node_state.contains("units") || !node_state["units"].is_object())
                node_state["units"] = nlohmann::json::object();
            if (!node_state.contains("subpackages") || !node_state["subpackages"].is_object())
                node_state["subpackages"] = nlohmann::json::object();
            node_state["status"] = "building";
            node_state["node_hash"] = node_hash;
            node_state["run_tests"] = run_tests_for_node;

            size_t first_invalid_step = node.steps.size();
            if (has_resume_units)
            {
                for (size_t step_index = 0; step_index < node.steps.size(); ++step_index)
                {
                    const auto &step = node.steps[step_index];
                    if (step.resume_unit.empty())
                        continue;
                    const std::string step_hash =
                        effective_node.compute_step_hash(step, inherited_env);
                    const auto &saved_units = node_state["units"];
                    const bool unit_is_complete =
                        saved_units.contains(step.resume_unit) &&
                        saved_units.at(step.resume_unit).value("status", std::string{}) == "completed" &&
                        saved_units.at(step.resume_unit).value("node_hash", std::string{}) == step_hash;
                    if (!unit_is_complete)
                    {
                        first_invalid_step = step_index;
                        break;
                    }
                }
                if (dependency_rebuilt || run_tests_enabled || force_reinstall)
                {
                    const auto first_unit = std::find_if(
                        node.steps.begin(), node.steps.end(),
                        [&](const core::BuildStep &step)
                        {
                            return has_package_units
                                       ? step.resume_unit.starts_with("package:")
                                       : !step.resume_unit.empty();
                        });
                    if (first_unit != node.steps.end())
                    {
                        first_invalid_step = std::min(
                            first_invalid_step,
                            static_cast<size_t>(
                                std::distance(node.steps.begin(), first_unit)));
                    }
                }
            }

            const auto persist_node_state = [&]
            {
                progress.packages[node_id] = node_state;
                save_build_progress(checkpoint_path, opts_.rootfs_dir,
                                    opts_.sources_dir, plan, progress);
            };
            if (!opts_.dry_run)
                persist_node_state();

            const core::SourceArtifact *primary_archive = nullptr;
            if (!self_extracting_package_group)
            {
                primary_archive = select_primary_archive(node, node.artifacts);
            }

            if (!opts_.dry_run)
            {
                prepare_node_artifacts(node, opts_);
            }

            /// @brief Applies offline-safe meson/cmake flags to a build command.
            ///
            /// @param step Build step owning the command.
            /// @param command Original command text.
            /// @return Command with offline flags injected when applicable.
            /// @throws None.
            const auto apply_offline_build_wrapping =
                [&](const core::BuildStep &step, std::string command)
            {
                if (step.role != core::CommandRole::Build ||
                    node.context == core::ExecContext::HostCrossUser)
                {
                    return command;
                }
                std::size_t pos = 0;
                while ((pos = command.find("meson setup", pos)) != std::string::npos)
                {
                    const bool left_boundary = pos == 0 || std::string(" \t\r\n;&|(").find(command[pos - 1]) != std::string::npos;
                    const std::size_t token_end = pos + 11;
                    const bool right_boundary = token_end == command.size() || std::string(" \t\r\n;&|)").find(command[token_end]) != std::string::npos;
                    if (!left_boundary || !right_boundary) { pos = token_end; continue; }
                    const std::size_t limit = find_simple_command_end(command, pos);
                    const std::string meson_segment = command.substr(pos, limit - pos);
                    if (meson_segment.find("--wrap-mode") == std::string::npos &&
                        meson_segment.find("wrap_mode=") == std::string::npos)
                    {
                        command.insert(pos + 11, " --wrap-mode=nodownload");
                        pos += 33;
                    }
                    else pos = limit;
                }
                pos = 0;
                while ((pos = command.find("cmake", pos)) != std::string::npos)
                {
                    const bool left_boundary = pos == 0 || std::string(" \t\r\n;&|(").find(command[pos - 1]) != std::string::npos;
                    const std::size_t token_end = pos + 5;
                    const bool right_boundary = token_end == command.size() || std::string(" \t\r\n;&|)").find(command[token_end]) != std::string::npos;
                    if (!left_boundary || !right_boundary) { pos = token_end; continue; }
                    const std::size_t limit = find_simple_command_end(command, pos);
                    const std::string segment = command.substr(pos, limit - pos);
                    if (segment.find("-DFETCHCONTENT_FULLY_DISCONNECTED") == std::string::npos &&
                        segment.find("cmake --") != 0 && segment.find("cmake -E") != 0 &&
                        segment.find("cmake -P") != 0 && segment.find("cmake -L") != 0 &&
                        segment.find("cmake -N") != 0)
                    {
                        command.insert(pos + 5, " -DFETCHCONTENT_FULLY_DISCONNECTED=ON");
                        pos += 39;
                    }
                    else pos = limit;
                }
                return command;
            };

            if (opts_.dry_run)
            {
                if (primary_archive)
                    std::cout << "[DRY-RUN EXTRACT] tar -xf "
                              << (opts_.sources_dir / primary_archive->filename).string()
                              << " -C " << opts_.sources_dir.string() << "\n";
                bool kernel_config_logged = false;
                const std::string kernel_tree =
                    primary_archive
                        ? (opts_.sources_dir /
                           archive_stem(primary_archive->filename)).string()
                        : std::string("extracted kernel tree");
                const auto log_kernel_configuration = [&]
                {
                    if (!kernel_node || kernel_config_logged)
                        return;
                    if (configured_kernel)
                        std::cout << "[DRY-RUN KERNEL-CONFIG] Copy "
                                  << configured_kernel->string() << " to "
                                  << (std::filesystem::path(kernel_tree) / ".config").string()
                                  << " and run make olddefconfig\n";
                    else
                        std::cout << "[DRY-RUN KERNEL-CONFIG] Run make defconfig in "
                                  << kernel_tree << "\n";
                    kernel_config_logged = true;
                };
                for (size_t step_index = 0; step_index < node.steps.size(); ++step_index)
                {
                    const auto &step = node.steps[step_index];
                    if (has_resume_units && !step.resume_unit.empty() &&
                        step_index < first_invalid_step)
                    {
                        std::cout << "  [SKIP] " << step.resume_unit << " already completed\n";
                        continue;
                    }
                    for (const auto &cmd : step.commands)
                    {
                        const std::string display_command =
                            step.resume_unit.starts_with("download:")
                                ? stage_grouped_downloads_offline(cmd, node)
                                : apply_offline_build_wrapping(step, cmd);
                        if (kernel_node && is_make_command(display_command) &&
                            display_command.find("mrproper") == std::string::npos)
                            log_kernel_configuration();
                        std::cout << "  $ " << display_command << "\n";
                        if (kernel_node && is_make_command(display_command) &&
                            display_command.find("mrproper") != std::string::npos)
                            log_kernel_configuration();
                    }
                }
                if (kernel_node)
                {
                    std::optional<std::filesystem::path> firmware_config_path;
                    if (configured_kernel)
                        firmware_config_path = configured_kernel;
                    else if (primary_archive)
                    {
                        const std::filesystem::path candidate =
                            opts_.sources_dir /
                            archive_stem(primary_archive->filename) / ".config";
                        std::error_code candidate_error;
                        if (std::filesystem::is_regular_file(candidate, candidate_error) &&
                            !candidate_error)
                            firmware_config_path = candidate;
                    }
                    if (firmware_config_path)
                    {
                        const ExtraFirmwareConfig firmware_config =
                            parse_extra_firmware_config(*firmware_config_path);
                        FirmwareStagingOptions firmware_options;
                        firmware_options.rootfs_dir = opts_.rootfs_dir;
                        firmware_options.source_cache_dir = opts_.source_cache_dir;
                        firmware_options.dry_run = true;
                        ensure_kernel_firmware(firmware_config, firmware_options);
                    }
                }
                continue;
            }

            const std::uintmax_t rootfs_bytes_before =
                rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope);
            const auto start = std::chrono::steady_clock::now();
            /// @brief Records package duration and signed rootfs disk change in node state.
            ///
            /// @return Elapsed package duration in whole seconds.
            /// @throws std::runtime_error If rootfs traversal fails.
            const auto record_package_metrics = [&]()
            {
                const auto elapsed_seconds =
                    std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
                const std::uintmax_t rootfs_bytes_after =
                    rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope);
                const double disk_delta_mb =
                    (static_cast<long double>(rootfs_bytes_after) -
                     static_cast<long double>(rootfs_bytes_before)) /
                    (1024.0L * 1024.0L);
                node_state["elapsed_seconds"] =
                    static_cast<std::int64_t>(elapsed_seconds);
                node_state["disk_delta_mb"] = disk_delta_mb;
                return elapsed_seconds;
            };
            const std::filesystem::path package_log_path =
                opts_.log_dir / "packages" /
                (sanitize_package_id(node.node_id) + ".log");
            {
                std::ofstream package_log(package_log_path, std::ios::trunc);
                if (!package_log)
                    throw std::runtime_error(
                        "Unable to create package log " + package_log_path.string() + ".");
            }
            std::filesystem::path workdir =
                node.context == core::ExecContext::HostCrossUser
                    ? opts_.sources_dir
                    : std::filesystem::path("/sources");
            // Manifests live in the target (<rootfs>/var/lib/alfs/manifests).
            const std::filesystem::path manifest_path =
                package_manifest_path(opts_.rootfs_dir, node.node_id);
            const std::filesystem::path previous_manifest_path =
                find_package_manifest(opts_.rootfs_dir, opts_.log_dir, node.node_id);
            if (!opts_.dry_run &&
                (!has_resume_units || first_invalid_step == 0) &&
                !previous_manifest_path.empty())
            {
                const PackageManifest old_manifest =
                    load_package_manifest(previous_manifest_path);
                std::set<std::string> protected_paths;
                for (const auto &[other_id, other] :
                     load_package_manifests(opts_.rootfs_dir, opts_.log_dir))
                {
                    if (other_id == node.node_id)
                        continue;
                    for (const TrackedFile &tracked : other.second.files)
                        protected_paths.insert(tracked.path);
                }
                const std::size_t removed = uninstall_package_manifest(
                    old_manifest, opts_.rootfs_dir, protected_paths);
                if (removed > 0)
                    std::cout << "[CLEAN] Removed " << removed
                              << " previous files for " << node.node_id << '\n';
            }

            if (kernel_node)
            {
                std::optional<std::filesystem::path> firmware_config_path;
                if (configured_kernel)
                    firmware_config_path = configured_kernel;
                else if (primary_archive)
                {
                    const std::filesystem::path candidate =
                        opts_.sources_dir /
                        archive_stem(primary_archive->filename) / ".config";
                    std::error_code candidate_error;
                    if (std::filesystem::is_regular_file(candidate, candidate_error) &&
                        !candidate_error)
                        firmware_config_path = candidate;
                }
                if (firmware_config_path)
                {
                    const ExtraFirmwareConfig firmware_config =
                        parse_extra_firmware_config(*firmware_config_path);
                    FirmwareStagingOptions firmware_options;
                    firmware_options.rootfs_dir = opts_.rootfs_dir;
                    firmware_options.source_cache_dir = opts_.source_cache_dir;
                    firmware_options.dry_run = false;
                    ensure_kernel_firmware(firmware_config, firmware_options);
                }
            }

            const bool should_track_files =
                opts_.track_files && !opts_.dry_run &&
                (node.context == core::ExecContext::ChrootRoot ||
                 node.context == core::ExecContext::ChrootUnprivileged);
            std::optional<RootfsSnapshot> before_snapshot;
            std::optional<OverlayStaging> overlay_staging;
            // Whatever happens below, later sandbox runs use the plain rootfs.
            struct OverlayMountReset
            {
                NamespaceJail &jail;
                ~OverlayMountReset() { jail.set_overlay_mounts({}); }
            } overlay_mount_reset{jail_};
            if (should_track_files)
            {
                OverlayStaging staging(
                    overlay_staging_directory(opts_.rootfs_dir, node.node_id),
                    opts_.rootfs_dir, overlay_submounts);
                if (staging.merge_pending())
                {
                    std::cout << "[MERGE] Finishing the interrupted install of "
                              << node.node_id << '\n';
                    (void)staging.merge();
                }
                // Resuming means completed units are being skipped, not merely
                // that the first unit comes after some unit-less steps.
                const bool resuming_inside_package =
                    has_resume_units &&
                    std::any_of(node.steps.begin(),
                                node.steps.begin() +
                                    static_cast<std::ptrdiff_t>(
                                        std::min(first_invalid_step, node.steps.size())),
                                [](const core::BuildStep &step)
                                { return !step.resume_unit.empty(); });
                bool use_overlay = opts_.tracking_method != TrackingMethod::Snapshot &&
                                   overlay_tracking_available(overlay_submounts);
                if (use_overlay && resuming_inside_package && !staging.has_layers())
                {
                    // Earlier steps wrote straight into the rootfs; stay consistent.
                    std::cout << "[TRACK] " << node.node_id
                              << " resumes a snapshot-tracked install\n";
                    use_overlay = false;
                }
                if (use_overlay)
                {
                    if (resuming_inside_package)
                        staging.ensure_layers();
                    else
                        staging.reset_layers();
                    jail_.set_overlay_mounts(staging.mounts());
                    overlay_staging.emplace(std::move(staging));
                }
                else
                {
                    if (staging.has_layers())
                    {
                        // Captured writes of an overlay attempt cannot be
                        // continued without overlays: start the package over.
                        if (resuming_inside_package)
                        {
                            std::cout << "[TRACK] " << node.node_id
                                      << " restarts: its earlier steps were captured in an "
                                         "overlay\n";
                            first_invalid_step = 0;
                        }
                    }
                    staging.discard();
                    before_snapshot = take_rootfs_snapshot(
                        opts_.rootfs_dir, opts_.sources_dir, snapshot_scope);
                }
            }

            std::optional<std::filesystem::path> extracted_source_dir;

            if (primary_archive)
            {
                const std::string stem = archive_stem(primary_archive->filename);
                const std::filesystem::path fallback_dir = opts_.sources_dir / stem;

                if (has_resume_units && first_invalid_step > 0 &&
                    std::filesystem::is_directory(fallback_dir))
                {
                    extracted_source_dir = fallback_dir;
                }
                else
                {
                    std::vector<std::filesystem::path> stale_directories;
                    for (const auto &entry :
                         std::filesystem::directory_iterator(opts_.sources_dir))
                    {
                        if (entry.is_directory())
                            stale_directories.push_back(entry.path());
                    }
                    for (const std::filesystem::path &stale_directory :
                         stale_directories)
                    {
                        std::error_code remove_error;
                        std::filesystem::remove_all(stale_directory, remove_error);
                        if (remove_error)
                            throw std::runtime_error(
                                "Unable to remove stale source tree " +
                                stale_directory.string() + ": " +
                                remove_error.message());
                    }

                    std::set<std::string> existing_entries;
                    for (const auto &entry :
                         std::filesystem::directory_iterator(opts_.sources_dir))
                        existing_entries.insert(entry.path().filename().string());

                    const std::filesystem::path archive_path =
                        opts_.sources_dir / primary_archive->filename;
                    const int extract_rc = run_command({
                        "tar", "-xf", archive_path.string(), "-C",
                        opts_.sources_dir.string()});
                    if (extract_rc != 0)
                        throw std::runtime_error(
                            "Unable to extract " + primary_archive->filename +
                            " (tar exit code " + std::to_string(extract_rc) + ").");

                    std::vector<std::filesystem::path> new_directories;
                    for (const auto &entry :
                         std::filesystem::directory_iterator(opts_.sources_dir))
                    {
                        if (existing_entries.contains(entry.path().filename().string()))
                            continue;
                        if (entry.is_directory())
                            new_directories.push_back(entry.path());
                    }

                    if (new_directories.size() == 1)
                        extracted_source_dir = new_directories.front();
                    else if (new_directories.empty())
                        throw std::runtime_error(
                            "Unable to determine the extracted source directory for " +
                            primary_archive->filename + ".");
                    else
                        throw std::runtime_error(
                            "Archive " + primary_archive->filename +
                            " created multiple top-level directories; cannot select a source tree.");
                }
            }

            auto env = effective_node.env_overrides;
            env["MAKEFLAGS"] = "-j" + std::to_string(opts_.jobs);
            if (node.context == core::ExecContext::ChrootRoot ||
                node.context == core::ExecContext::ChrootUnprivileged)
                env["LFS"] = "/";

            if (kernel_node && configured_kernel)
            {
                if (!extracted_source_dir)
                    throw std::runtime_error(
                        "Kernel configuration requires an extracted kernel source tree.");
                const std::filesystem::path config_staging_path =
                    *extracted_source_dir / ".alfs-kernel-config";
                std::error_code copy_error;
                std::filesystem::copy_file(
                    *configured_kernel, config_staging_path,
                    std::filesystem::copy_options::overwrite_existing,
                    copy_error);
                if (copy_error)
                    throw std::runtime_error(
                        "Unable to stage the configured kernel .config: " +
                        copy_error.message());
            }

            bool kernel_configuration_applied = false;
            const auto kernel_configuration_command = [&]()
                -> std::optional<std::string>
            {
                if (!kernel_node || kernel_configuration_applied)
                    return std::nullopt;
                if (!extracted_source_dir)
                    throw std::runtime_error(
                        "Kernel configuration requires an extracted kernel source tree.");

                kernel_configuration_applied = true;
                if (configured_kernel)
                    return "cp .alfs-kernel-config .config && make olddefconfig";
                return "make defconfig";
            };
            const auto append_script = [](std::string &script,
                                         std::string_view command)
            {
                if (!script.empty() && script.back() != '\n')
                    script.push_back('\n');
                script.append(command);
            };
            const std::string chroot_profile_source =
                "for _alfs_prof in /etc/profile.d/*.sh; do "
                "[ -r \"$_alfs_prof\" ] && . \"$_alfs_prof\"; done";
            const auto compose_step_script = [&](const core::BuildStep &step)
            {
                std::string script;
                for (const std::string &original_command : step.commands)
                {
                    std::string command =
                        step.resume_unit.starts_with("download:")
                            ? stage_grouped_downloads_offline(original_command, node)
                            : apply_offline_build_wrapping(step, original_command);
                    const bool make_command =
                        kernel_node && is_make_command(command);
                    const bool mrproper_command =
                        make_command &&
                        command.find("mrproper") != std::string::npos;
                    if (make_command && !mrproper_command)
                    {
                        if (const auto config_command =
                                kernel_configuration_command())
                            append_script(script, *config_command);
                    }
                    append_script(script, command);
                    if (mrproper_command)
                    {
                        if (const auto config_command =
                                kernel_configuration_command())
                            append_script(script, *config_command);
                    }
                }
                if (!script.empty() &&
                    (node.context == core::ExecContext::ChrootRoot ||
                     node.context == core::ExecContext::ChrootUnprivileged))
                {
                    script = chroot_profile_source + "\n" + script;
                }
                return script;
            };
            const auto allow_failure_script = [](const std::string &script)
            {
                return "( set -e\n" + script + "\n) || true";
            };
            /// @brief Wraps a failure-tolerant step for a shared shell session.
            ///
            /// @details The step still runs in a `set -e` subshell so its first
            /// failing command ends it without failing the package, but its
            /// exported variables are written out on exit and sourced back into
            /// the parent session, so later steps keep settings such as
            /// XORG_PREFIX.
            const auto allow_failure_session_script =
                [](const std::string &script)
            {
                return std::string(
                           "_alfs_af_env=$(mktemp \"${TMPDIR:-/tmp}/.alfs-af.XXXXXX\") || "
                           "_alfs_af_env=\n"
                           "( set -e\n"
                           "if [ -n \"$_alfs_af_env\" ]; then trap 'export -p | "
                           "grep -v -E \"^(declare -[a-zA-Z-]* |export )"
                           "(BASHOPTS|EUID|PPID|SHELLOPTS|UID)=\" > \"$_alfs_af_env\"; "
                           "declare -fx >> \"$_alfs_af_env\" 2>/dev/null' EXIT; fi\n") +
                       script +
                       "\n) || true\n"
                       "if [ -n \"$_alfs_af_env\" ]; then "
                       "[ -s \"$_alfs_af_env\" ] && . \"$_alfs_af_env\"; "
                       "rm -f \"$_alfs_af_env\"; fi; unset _alfs_af_env";
            };
            const auto persist_failed_step = [&](const core::BuildStep &step)
            {
                node_state["status"] = "failed";
                record_package_metrics();
                if (!step.resume_unit.empty())
                {
                    const nlohmann::json failed_unit = {
                        {"status", "failed"},
                        {"node_hash",
                         effective_node.compute_step_hash(step, inherited_env)}};
                    node_state["units"][step.resume_unit] = failed_unit;
                    if (step.resume_unit.starts_with("package:"))
                        node_state["subpackages"][step.resume_unit] = failed_unit;
                }
                persist_node_state();
            };

            const bool persist_step_environment_across_steps =
                has_resume_units && node.steps.size() > 1;
            const std::filesystem::path env_state_host_path =
                opts_.sources_dir /
                (".alfs-env-" + sanitize_package_id(node.node_id) + ".sh");
            std::optional<ScopedEnvStateFile> env_state_cleanup_guard;
            const std::string env_state_sandbox_path =
                node.context == core::ExecContext::HostCrossUser
                    ? env_state_host_path.string()
                    : ("/sources/" + env_state_host_path.filename().string());
            const std::string env_state_source =
                "_alfs_env_state=" + shell_quote(env_state_sandbox_path) + "\n" +
                "if [ -r \"$_alfs_env_state\" ]; then . \"$_alfs_env_state\"; fi\n";
            const std::string env_state_trap =
                "trap '_alfs_rc=$?; export -p | while IFS= read -r _alfs_line; do "
                "case \"$_alfs_line\" in "
                "\"declare -\"*BASHOPTS=*|\"declare -\"*EUID=*|\"declare -\"*PPID=*|"
                "\"declare -\"*SHELLOPTS=*|\"declare -\"*UID=*|"
                "\"export BASHOPTS=\"*|\"export EUID=\"*|\"export PPID=\"*|"
                "\"export SHELLOPTS=\"*|\"export UID=\"*) ;; "
                "*) printf \"%s\\n\" \"$_alfs_line\" ;; "
                "esac; done > \"$_alfs_env_state\"; "
                // Exported shell functions (e.g. the Xorg pages' `as_root`) must
                // survive into later resume units as well.
                "declare -fx >> \"$_alfs_env_state\" 2>/dev/null; "
                "exit \"$_alfs_rc\"' EXIT\n";
            const auto persist_step_environment =
                [&](const std::string &script)
            {
                std::string body;
                if (script.rfind(chroot_profile_source, 0) == 0)
                {
                    body = chroot_profile_source;
                    append_script(body, env_state_source);
                    append_script(body, env_state_trap);
                    std::string rest =
                        script.substr(chroot_profile_source.size());
                    if (!rest.empty() && rest.front() == '\n')
                        rest.erase(rest.begin());
                    if (!rest.empty())
                        append_script(body, rest);
                }
                else
                {
                    body = env_state_source;
                    append_script(body, env_state_trap);
                    append_script(body, script);
                }
                return "(\n" + body + "\n)";
            };
            if (persist_step_environment_across_steps)
            {
                env_state_cleanup_guard.emplace(env_state_host_path);
            }

            if (!has_resume_units)
            {
                std::string package_script;
                for (const core::BuildStep &step : node.steps)
                {
                    if (step.role == core::CommandRole::Test && !run_tests_for_node)
                        continue;

                    std::string step_script = compose_step_script(step);
                    if (step_script.empty())
                        continue;
                    // Single-session package_script already executes every step
                    // sequentially in one shell session, preserving exports and cwd.
                    if (step.allow_failure)
                        step_script = allow_failure_session_script(step_script);
                    append_script(package_script, step_script);
                }

                if (!package_script.empty())
                {
                    if (extracted_source_dir)
                        package_script = command_in_source_tree(
                            package_script, *extracted_source_dir,
                            opts_.sources_dir, node.context);
                    const int rc = jail_.run_in_context(
                        node.context, package_script, env, workdir,
                        effective_env_preamble, package_log_path, opts_.verbose);
                    if (rc != 0)
                    {
                        std::cerr << "[ERROR] Package " << node.node_id
                                  << " failed with exit code " << rc << "\n";
                        print_package_log_tail(package_log_path);
                        node_state["status"] = "failed";
                        record_package_metrics();
                        persist_node_state();
                        return false;
                    }
                }
            }
            else
            {
                for (size_t step_index = 0; step_index < node.steps.size(); ++step_index)
                {
                    const core::BuildStep &step = node.steps[step_index];
                    if (!step.resume_unit.empty() &&
                        step_index < first_invalid_step)
                    {
                        std::cout << "[SKIP]  " << node.node_id << "/"
                                  << step.resume_unit << " already completed\n";
                        continue;
                    }

                    const bool skip_tests =
                        step.role == core::CommandRole::Test && !run_tests_for_node;
                    if (skip_tests)
                    {
                        // Record a skipped test unit as done; otherwise every
                        // --resume would restart the group from this unit. A
                        // later run with tests enabled re-runs it anyway.
                        if (!step.resume_unit.empty())
                        {
                            node_state["units"][step.resume_unit] = {
                                {"status", "completed"},
                                {"node_hash",
                                 effective_node.compute_step_hash(step, inherited_env)}};
                            persist_node_state();
                        }
                        continue;
                    }

                    std::string step_script = compose_step_script(step);
                    if (!step_script.empty())
                    {
                        if (persist_step_environment_across_steps)
                            step_script = persist_step_environment(step_script);
                        if (step.allow_failure)
                            step_script = allow_failure_script(step_script);
                        if (extracted_source_dir)
                            step_script = command_in_source_tree(
                                step_script, *extracted_source_dir,
                                opts_.sources_dir, node.context);

                        const int rc = jail_.run_in_context(
                            node.context, step_script, env, workdir,
                            effective_env_preamble, package_log_path, opts_.verbose);
                        if (rc != 0 && !step.allow_failure)
                        {
                            std::cerr << "[ERROR] Package " << node.node_id
                                      << (step.resume_unit.empty()
                                              ? ""
                                              : " unit " + step.resume_unit)
                                      << " failed with exit code " << rc << "\n";
                            print_package_log_tail(package_log_path);
                            persist_failed_step(step);
                            return false;
                        }
                    }

                    if (!step.resume_unit.empty())
                    {
                        const nlohmann::json completed_unit = {
                            {"status", "completed"},
                            {"node_hash",
                             effective_node.compute_step_hash(step, inherited_env)}};
                        node_state["units"][step.resume_unit] = completed_unit;
                        if (step.resume_unit.starts_with("package:"))
                            node_state["subpackages"][step.resume_unit] = completed_unit;
                        persist_node_state();
                        std::cout << "[OK]    " << node.node_id << "/"
                                  << step.resume_unit << " completed\n";
                    }
                }
            }
            if (extracted_source_dir)
            {
                std::error_code cleanup_error;
                std::filesystem::remove_all(*extracted_source_dir, cleanup_error);
                if (cleanup_error)
                    throw std::runtime_error(
                        "Package succeeded, but source cleanup failed for " +
                        extracted_source_dir->string() + ": " +
                        cleanup_error.message());
            }
            std::vector<MergedEntry> merged_entries;
            if (overlay_staging)
            {
                // Move the captured writes into the rootfs; exactly these
                // paths belong to the package.
                jail_.set_overlay_mounts({});
                merged_entries = overlay_staging->merge();
                if (overlay_staging->removed_count() > 0)
                    std::cout << "[MERGE] " << node.node_id << " removed "
                              << overlay_staging->removed_count() << " existing entries\n";
            }
            if (opts_.del_la_files && !opts_.dry_run &&
                (node.context == core::ExecContext::ChrootRoot ||
                 node.context == core::ExecContext::ChrootUnprivileged))
            {
                (void)remove_obsolete_libtool_archives(opts_.rootfs_dir);
            }
            const std::filesystem::path manifest_ownership_log =
                opts_.target_mode == TargetMode::Live
                    ? std::filesystem::path{}
                    : opts_.log_dir / "ownership-map.tsv";
            std::optional<PackageManifest> computed_manifest;
            if (overlay_staging)
            {
                std::vector<std::pair<std::string, bool>> paths;
                paths.reserve(merged_entries.size());
                for (const MergedEntry &entry : merged_entries)
                    paths.emplace_back(entry.path, entry.preexisting);
                computed_manifest = compute_manifest_for_paths(
                    node.node_id, node_hash, opts_.rootfs_dir, paths, manifest_ownership_log,
                    {"/proc", "/sys", "/dev", "/run", "/tmp", "/sources", "/var/lib/alfs"});
            }
            else if (before_snapshot)
            {
                const RootfsSnapshot after_snapshot =
                    take_rootfs_snapshot(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope);
                computed_manifest = compute_package_manifest(
                    node.node_id,
                    node_hash,
                    opts_.rootfs_dir,
                    *before_snapshot,
                    after_snapshot,
                    manifest_ownership_log);
            }
            if (computed_manifest)
            {
                const PackageManifest &manifest = *computed_manifest;
                {
                    std::unordered_map<std::string, std::string> existing_owners;
                    for (const auto &[other_id, other] :
                         load_package_manifests(opts_.rootfs_dir, opts_.log_dir))
                    {
                        if (other_id == node.node_id)
                            continue;
                        for (const TrackedFile &other_file : other.second.files)
                        {
                            if (other_file.type == "file" ||
                                other_file.type == "symlink")
                                existing_owners[other_file.path] = other_id;
                        }
                    }
                    for (const TrackedFile &tracked : manifest.files)
                    {
                        if (tracked.type != "file" &&
                            tracked.type != "symlink")
                            continue;
                        if (tracked.type == "symlink" &&
                            (tracked.path == "/bin" || tracked.path == "/lib" ||
                             tracked.path == "/lib64" || tracked.path == "/sbin"))
                            continue;
                        if (const auto owner_it = existing_owners.find(tracked.path);
                            owner_it != existing_owners.end())
                        {
                            std::cerr << "[WARN] File conflict: "
                                      << tracked.path << " installed by "
                                      << node.node_id << " overwrites file from "
                                      << owner_it->second << '\n';
                        }
                    }
                }
                save_package_manifest(manifest, manifest_path);
                if (previous_manifest_path != manifest_path && !previous_manifest_path.empty())
                {
                    std::error_code legacy_error;
                    std::filesystem::remove(previous_manifest_path, legacy_error);
                }
                if (opts_.package_format != PackageFormat::None &&
                    !manifest.files.empty())
                {
                    PackageExportOptions pkg_opts;
                    pkg_opts.format = opts_.package_format;
                    pkg_opts.output_dir = opts_.package_dir;
                    pkg_opts.target_arch = plan.target_arch;
                    pkg_opts.distro_name = plan.distro_name;
                    const std::filesystem::path pkg_path =
                        export_binary_package(
                            node, manifest, opts_.rootfs_dir, pkg_opts);
                    std::cout << "[PKG]   Exported "
                              << pkg_path.filename().string() << '\n';
                }
                // The manifest is saved; the journal is no longer needed.
                if (overlay_staging)
                    overlay_staging->discard();
            }
            const auto elapsed_seconds = record_package_metrics();
            std::cout << "[OK]    " << node.node_id << " finished in "
                      << elapsed_seconds << "s\n";
            if (!opts_.dry_run)
            {
                node_state["status"] = "completed";
                persist_node_state();
                record_installed_package(
                    opts_.rootfs_dir, installed_database, plan, effective_node,
                    node_hash, opts_.explicit_install_packages, false);
            }
        }
        if (opts_.strip_binaries)
        {
            if (opts_.dry_run)
            {
                std::cout << "[DRY-RUN STRIP] Stripping debug symbols in ChrootRoot\n";
            }
            else
            {
                std::cout << "[STRIP] Stripping debug symbols from libraries and binaries...\n";
                const int strip_result = jail_.run_in_context(
                    core::ExecContext::ChrootRoot,
                    make_debug_symbol_strip_script(), {},
                    std::filesystem::path("/"));
                if (strip_result != 0)
                {
                    std::cerr << "[ERROR] Debug-symbol stripping failed with exit code "
                              << strip_result << "\n";
                    return false;
                }
            }
        }
        if (!opts_.dry_run && !opts_.no_export)
            export_rootfs(
                plan, opts_.rootfs_dir, opts_.output_file,
                opts_.log_dir / "ownership-map.tsv");
        return true;
    }
} // namespace alfs::runner
