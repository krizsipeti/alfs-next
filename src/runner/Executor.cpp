#include "alfs/runner/Executor.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/core/SystemConfig.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/HttpDownload.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/KernelFirmware.hpp"
#include "alfs/runner/Optimization.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <curl/curl.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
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
#include <unordered_map>
#include <utility>
#include <vector>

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
void save_build_progress(const std::filesystem::path &checkpoint_path,
                         const std::filesystem::path &rootfs, const std::filesystem::path &sources,
                         const core::BuildPlan &plan, const BuildCheckpoint &progress)
{
    const auto temporary_path =
        checkpoint_path.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid()));
    std::ofstream output(temporary_path, std::ios::trunc);
    if (!output)
        throw std::runtime_error("Cannot write build checkpoint: " + temporary_path);

    nlohmann::json checkpoint = {{"version", 7},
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
std::size_t remove_obsolete_libtool_archives(const std::filesystem::path &rootfs)
{
    std::size_t removed_count = 0;
    for (const std::filesystem::path &library_directory :
         {rootfs / "usr" / "lib", rootfs / "usr" / "local" / "lib"})
    {
        std::error_code status_error;
        const std::filesystem::file_status directory_status =
            std::filesystem::symlink_status(library_directory, status_error);
        if (status_error == std::errc::no_such_file_or_directory)
            continue;
        if (status_error)
            throw std::runtime_error("Unable to inspect library directory " +
                                     library_directory.string() + ": " + status_error.message());
        if (!std::filesystem::is_directory(directory_status))
            continue;

        std::filesystem::recursive_directory_iterator current(
            library_directory, std::filesystem::directory_options::none, status_error);
        if (status_error)
            throw std::runtime_error("Unable to traverse library directory " +
                                     library_directory.string() + ": " + status_error.message());
        const std::filesystem::recursive_directory_iterator end;
        while (current != end)
        {
            const std::filesystem::path entry_path = current->path();
            const std::filesystem::file_status entry_status = current->symlink_status(status_error);
            if (status_error)
                throw std::runtime_error("Unable to inspect library file " + entry_path.string() +
                                         ": " + status_error.message());

            if (std::filesystem::is_regular_file(entry_status) && entry_path.extension() == ".la" &&
                entry_path.string().find("ImageMagick") == std::string::npos)
            {
                std::filesystem::remove(entry_path, status_error);
                if (status_error)
                    throw std::runtime_error("Unable to remove obsolete Libtool archive " +
                                             entry_path.string() + ": " + status_error.message());
                ++removed_count;
            }

            current.increment(status_error);
            if (status_error)
                throw std::runtime_error("Unable to continue traversing library directory " +
                                         library_directory.string() + ": " +
                                         status_error.message());
        }
    }
    return removed_count;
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
        result.push_back(std::isalnum(character) != 0 || character == '-' || character == '_'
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
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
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
void record_installed_package(const std::filesystem::path &rootfs, InstalledDatabase &database,
                              const core::BuildPlan &plan, const core::PackageNode &node,
                              const std::string &node_hash,
                              const std::vector<std::string> &explicit_install_packages,
                              bool preserve_timestamp)
{
    const auto existing = database.packages.find(node.node_id);
    const bool was_explicit =
        existing != database.packages.end() && existing->second.explicit_install;
    const bool explicitly_requested =
        std::any_of(explicit_install_packages.begin(), explicit_install_packages.end(),
                    [&](const std::string &requested)
                    {
                        // "blfs:xorg7-lib/libX11" requests a member of the group.
                        return requested == node.node_id ||
                               requested.starts_with(node.node_id + core::kGroupMemberSeparator);
                    });
    const bool is_base_package =
        node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS;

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
    record.explicit_install = was_explicit || (explicitly_requested && !is_base_package);
    record.installed_at = preserve_timestamp && existing != database.packages.end() &&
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
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string file_digest(const std::filesystem::path &path, const std::string &algorithm)
{
    const std::string normalized_algorithm = lowercase(algorithm);
    const EVP_MD *digest_type = nullptr;
    if (normalized_algorithm == "sha256")
        digest_type = EVP_sha256();
    else if (normalized_algorithm == "md5")
        digest_type = EVP_md5();
    else
        throw std::runtime_error("Unsupported checksum algorithm '" + algorithm + "'.");

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                    EVP_MD_CTX_free);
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
            EVP_DigestUpdate(context.get(), buffer.data(), static_cast<size_t>(count)) != 1)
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
        throw std::runtime_error("Checksum mismatch for " + artifact.filename + ": expected " +
                                 artifact.checksum + ", got " + actual + ".");
}

/// @brief Generates a process- and thread-unique temporary path beside a cache entry.
///
/// @param destination Final cache file path.
/// @return Unique temporary path suitable for an atomic replacement.
/// @throws None.
std::filesystem::path unique_cache_temporary_path(const std::filesystem::path &destination)
{
    static std::atomic_size_t sequence{0};
    return destination.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid())) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

/// @brief Copies a file through a temporary path and atomically renames it into place.
///
/// @param source Existing file to copy.
/// @param destination Final file path to replace.
/// @param temporary_path Unique temporary file path on the destination filesystem.
/// @throws std::runtime_error If copying, cleanup, or atomic replacement fails.
void copy_file_atomically(const std::filesystem::path &source,
                          const std::filesystem::path &destination,
                          const std::filesystem::path &temporary_path)
{
    std::error_code error;
    std::filesystem::remove(temporary_path, error);
    if (error)
    {
        throw std::runtime_error("Unable to remove stale temporary copy " +
                                 temporary_path.string() + ": " + error.message());
    }

    error.clear();
    const bool copied = std::filesystem::copy_file(source, temporary_path, error);
    if (!copied || error)
    {
        const std::string copy_error = error ? error.message() : "file copy did not complete";
        std::error_code cleanup_error;
        std::filesystem::remove(temporary_path, cleanup_error);
        throw std::runtime_error("Unable to copy " + source.string() + " to " +
                                 temporary_path.string() + ": " + copy_error);
    }

    error.clear();
    std::filesystem::rename(temporary_path, destination, error);
    if (error)
    {
        std::error_code cleanup_error;
        std::filesystem::remove(temporary_path, cleanup_error);
        throw std::runtime_error("Unable to atomically replace " + destination.string() + ": " +
                                 error.message());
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
        formatted << std::fixed << std::setprecision(precision) << value << " "
                  << units[unit_index];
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
    std::transform(lowercase_filename.begin(), lowercase_filename.end(), lowercase_filename.begin(),
                   [](unsigned char character)
                   { return static_cast<char>(std::tolower(character)); });
    return lowercase_filename.ends_with(".tar.xz") || lowercase_filename.ends_with(".tar.gz") ||
           lowercase_filename.ends_with(".tar.bz2") || lowercase_filename.ends_with(".tar.zst") ||
           lowercase_filename.ends_with(".tgz") || lowercase_filename.ends_with(".tar") ||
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
        throw std::runtime_error("Unable to inspect downloaded archive " + path.string() + ".");
    }

    std::array<char, 512> bytes{};
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (input.bad())
    {
        throw std::runtime_error("Unable to read downloaded archive " + path.string() + ".");
    }

    const std::size_t length = static_cast<std::size_t>(input.gcount());
    std::size_t first = 0;
    while (first < length && std::isspace(static_cast<unsigned char>(bytes[first])) != 0)
    {
        ++first;
    }
    std::string prefix(bytes.data() + first, length - first);
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char character)
                   { return static_cast<char>(std::tolower(character)); });
    return prefix.starts_with("<!doctype html") || prefix.starts_with("<html");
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
void render_download_progress(DownloadProgressState &state, curl_off_t dltotal, curl_off_t dlnow,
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

    const bool elapsed =
        !state.rendered_any || (now - state.last_render) >= std::chrono::milliseconds(150);
    if (!force && state.rendered_any && percent == state.last_percent &&
        (!elapsed || dlnow == state.last_dlnow))
    {
        return;
    }

    std::ostringstream line;
    const size_t completed = state.completed_count->load(std::memory_order_relaxed);
    line << "\r\033[K[FETCH] (" << completed << "/" << state.total_count << ") " << state.label
         << ": ";
    if (percent >= 0)
    {
        line << std::setw(3) << percent << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(std::max(dlnow, curl_off_t{0})))
             << " / " << format_byte_size(static_cast<std::uintmax_t>(dltotal)) << ")";
    }
    else if (dlnow > 0)
    {
        line << "--% (" << format_byte_size(static_cast<std::uintmax_t>(dlnow)) << ")";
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
void log_download_progress(DownloadProgressState &state, curl_off_t dltotal, curl_off_t dlnow)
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
        const curl_off_t clamped = std::clamp(dlnow, curl_off_t{0}, dltotal);
        const double percentage =
            static_cast<double>(clamped) * 100.0 / static_cast<double>(dltotal);
        line << std::fixed << std::setprecision(1) << percentage << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(clamped)) << " / "
             << format_byte_size(static_cast<std::uintmax_t>(dltotal)) << ")";
    }
    else
    {
        line << format_byte_size(static_cast<std::uintmax_t>(std::max(dlnow, curl_off_t{0})))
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
int curl_progress_callback(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                           curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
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
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
           code == CURLE_PARTIAL_FILE || code == CURLE_OPERATION_TIMEDOUT ||
           code == CURLE_SSL_CONNECT_ERROR || code == CURLE_GOT_NOTHING ||
           code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR;
}

void ensure_curl_initialized()
{
    ensure_libcurl_initialized();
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
void download_artifact(const core::PackageNode &node, const core::SourceArtifact &artifact,
                       const std::string &url, const std::filesystem::path &part_path,
                       std::mutex &output_mutex, std::atomic_size_t &completed_count,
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
        std::cout << "[FETCH] (" << completed << "/" << total_count << ") Downloading "
                  << progress.label << "...\n"
                  << std::flush;
    }

    static constexpr int max_attempts = 5;
    static constexpr std::array<long long, max_attempts - 1> retry_backoff_seconds{2, 5, 12, 25};
    static constexpr std::array<std::string_view, 4> user_agents = {
        "Wget/1.21.4", "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) Gecko/20100101 Firefox/136.0",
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
            throw std::runtime_error("Unable to open temporary download file " +
                                     part_path.string() + ".");
        }

        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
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
        curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, user_agents[user_agent_index].data());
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
        const bool html_landing_page = last_code == CURLE_OK && output &&
                                       is_binary_archive_filename(artifact.filename) &&
                                       has_html_document_prefix(part_path);
        if (html_landing_page)
        {
            last_code = CURLE_HTTP_RETURNED_ERROR;
            last_http_code = 403;
            last_error = "server returned an HTML challenge or landing page instead of an archive";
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
                throw std::runtime_error("Unable to inspect downloaded source file " +
                                         part_path.string() + ": " + size_error.message());
            }
            if (progress.is_tty)
            {
                std::lock_guard lock(output_mutex);
                const size_t completed =
                    completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                std::cout << "\r\033[K";
                std::cout << "[FETCH] (" << completed << "/" << total_count << ") "
                          << progress.label << ": 100% (" << format_byte_size(final_size) << ")\n"
                          << std::flush;
            }
            else
            {
                std::lock_guard lock(output_mutex);
                const size_t completed =
                    completed_count.fetch_add(1, std::memory_order_relaxed) + 1;
                std::cout << "[FETCH] (" << completed << "/" << total_count << ") "
                          << progress.label << ": 100% (" << format_byte_size(final_size) << ")\n"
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
            long long retry_delay = retry_backoff_seconds[static_cast<std::size_t>(attempt - 1)];
            if (last_http_code == 429 || last_http_code == 503)
            {
                curl_off_t retry_after = 0;
                if (curl_easy_getinfo(curl.get(), CURLINFO_RETRY_AFTER, &retry_after) == CURLE_OK &&
                    retry_after > 0)
                {
                    const long long bounded_retry_after =
                        std::clamp<long long>(static_cast<long long>(retry_after), 1LL, 60LL);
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
                user_agent_index = (user_agent_index + 1) % user_agents.size();
            }

            const std::string_view user_agent_profile =
                user_agent_index == 1 || user_agent_index == 2
                    ? "browser"
                    : (user_agent_index == 0 ? "Wget" : "curl");
            const std::string retry_reason =
                last_http_code > 0 ? "HTTP " + std::to_string(last_http_code) : last_error;
            {
                std::lock_guard lock(output_mutex);
                std::cout << "[FETCH] Retrying " << artifact.filename << " after " << retry_reason
                          << " in " << retry_delay << "s (attempt " << attempt << "/"
                          << max_attempts << "), using " << user_agent_profile << " User-Agent...\n"
                          << std::flush;
            }
            std::this_thread::sleep_for(std::chrono::seconds(retry_delay));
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
    throw std::runtime_error("Unable to download " + artifact.filename + ": " + last_error + ".");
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
std::string command_in_source_tree(std::string_view command,
                                   const std::filesystem::path &source_dir,
                                   const std::filesystem::path &sources_dir,
                                   core::ExecContext context)
{
    const std::filesystem::path sandbox_sources_dir = context == core::ExecContext::HostCrossUser
                                                          ? sources_dir
                                                          : std::filesystem::path("/sources");
    const std::filesystem::path sandbox_source_dir = sandbox_sources_dir / source_dir.filename();
    return "cd -- " + shell_quote(sandbox_source_dir.string()) + "\n" + std::string(command) +
           "\ncd -- " + shell_quote(sandbox_sources_dir.string());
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
            if (index < command.size() && command[index] == '\r' && index + 1 < command.size() &&
                command[index + 1] == '\n')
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
             (character == '&' && index + 1 < command.size() && command[index + 1] == '&')))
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
std::string stage_grouped_downloads_offline(const std::string &command,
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
            std::find(filenames.begin(), filenames.end(), artifact.filename) == filenames.end())
            filenames.push_back(artifact.filename);
    }

    std::string staged = "# [alfs] Offline build: sources were verified by the executor; "
                         "the book's download command is replaced.\n";
    if (directory.empty() || filenames.empty())
        return staged + ":";

    staged += "mkdir -p " + shell_quote(directory) + " &&\ncd " + shell_quote(directory) +
              " &&\nfor _alfs_src in";
    for (const std::string &filename : filenames)
        staged += " " + shell_quote(filename);
    staged += "; do\n"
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
            normalized.push_back(static_cast<char>(std::tolower(character)));
    }
    return normalized;
}

/// @brief Selects the archive most likely to contain the package source tree.
///
/// @param node Package node whose primary source is being selected.
/// @param artifacts Non-patch archive candidates in package order.
/// @return Pointer to the best matching archive, or the first archive when no name matches.
/// @throws None.
const core::SourceArtifact *
select_primary_archive(const core::PackageNode &node,
                       const std::vector<core::SourceArtifact> &artifacts)
{
    const core::SourceArtifact *fallback = nullptr;
    const std::string xml_name = normalize_primary_name(node.xml_id);
    const std::string package_name = normalize_primary_name(node.name);
    const std::string node_name = normalize_primary_name(
        node.node_id.find(':') == std::string::npos
            ? node.node_id
            : std::string_view(node.node_id).substr(node.node_id.find(':') + 1));

    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (artifact.is_patch || !is_archive_filename(artifact.filename))
            continue;
        if (fallback == nullptr)
            fallback = &artifact;

        const std::string stem = normalize_primary_name(archive_stem(artifact.filename));
        if (!xml_name.empty() && stem == xml_name)
            return &artifact;
    }
    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (artifact.is_patch || !is_archive_filename(artifact.filename))
            continue;
        const std::string stem = normalize_primary_name(archive_stem(artifact.filename));
        for (const std::string &candidate : {xml_name, node_name, package_name})
        {
            if (!candidate.empty() && (stem.find(candidate) == 0 || candidate.find(stem) == 0))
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
        throw std::runtime_error("Unable to inspect system configuration path " + path.string() +
                                 ": " + ec.message());
    return status.type() != std::filesystem::file_type::not_found;
}

void write_file_if_missing(const std::filesystem::path &path, const std::string &contents)
{
    if (has_path_entry(path))
        return;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to create system configuration file " + path.string() +
                                 ".");
    output << contents;
    output.close();
    if (!output)
        throw std::runtime_error("Failed while writing system configuration file " + path.string() +
                                 ".");
}

/// @brief Replaces known template tokens in an existing regular configuration file.
///
/// @param path File to inspect; symlinks and missing paths are left untouched.
/// @param replacements Ordered token and replacement string pairs.
/// @return True when the file contents were changed.
/// @throws std::runtime_error If the file cannot be read or rewritten.
bool replace_file_placeholders(const std::filesystem::path &path,
                               const std::vector<std::pair<std::string, std::string>> &replacements)
{
    std::error_code status_error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(path, status_error);
    if (status_error == std::errc::no_such_file_or_directory)
        return false;
    if (status_error)
        throw std::runtime_error("Unable to inspect network configuration file " + path.string() +
                                 ": " + status_error.message());
    if (!std::filesystem::is_regular_file(status))
        return false;

    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read network configuration file " + path.string() +
                                 ".");
    std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error("Failed while reading network configuration file " +
                                 path.string() + ".");

    bool changed = false;
    for (const auto &[placeholder, value] : replacements)
    {
        if (placeholder.empty() || value.empty())
            continue;
        std::size_t position = 0;
        while ((position = contents.find(placeholder, position)) != std::string::npos)
        {
            contents.replace(position, placeholder.size(), value);
            position += value.size();
            changed = true;
        }
    }
    if (!changed)
        return false;

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to update network configuration file " + path.string() +
                                 ".");
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output)
        throw std::runtime_error("Failed while writing network configuration file " +
                                 path.string() + ".");
    return true;
}

/// @brief Applies configured systemd network values to standard book placeholders.
///
/// @param rootfs Target root filesystem containing generated network files.
/// @param plan Plan metadata and optional network values.
/// @return None.
/// @throws std::runtime_error If a target network file cannot be inspected or updated.
void apply_systemd_network_overrides(const std::filesystem::path &rootfs,
                                     const core::BuildPlan &plan)
{
    if (plan.init_system != "systemd")
        return;

    const core::SystemConfig &system = plan.system;
    std::vector<std::pair<std::string, std::string>> network_replacements;
    if (!system.network_device.empty())
        network_replacements.emplace_back("<network-device-name>", system.network_device);
    if (!system.ip_address.empty())
    {
        network_replacements.emplace_back("192.168.0.2/24", system.ip_address);
        network_replacements.emplace_back("192.168.0.2", system.ip_address);
    }
    if (!system.gateway.empty())
        network_replacements.emplace_back("192.168.0.1", system.gateway);

    if (!network_replacements.empty())
    {
        const std::filesystem::path network_directory = rootfs / "etc" / "systemd" / "network";
        std::error_code directory_error;
        const std::filesystem::file_status directory_status =
            std::filesystem::symlink_status(network_directory, directory_error);
        if (directory_error != std::errc::no_such_file_or_directory && directory_error)
        {
            throw std::runtime_error("Unable to inspect systemd network directory " +
                                     network_directory.string() + ": " + directory_error.message());
        }
        if (!directory_error && std::filesystem::is_directory(directory_status))
        {
            std::filesystem::directory_iterator current(
                network_directory, std::filesystem::directory_options::none, directory_error);
            if (directory_error)
                throw std::runtime_error("Unable to list systemd network directory " +
                                         network_directory.string() + ": " +
                                         directory_error.message());
            const std::filesystem::directory_iterator end;
            while (current != end)
            {
                if (current->path().extension() == ".network")
                {
                    (void)replace_file_placeholders(current->path(), network_replacements);
                }
                current.increment(directory_error);
                if (directory_error)
                    throw std::runtime_error(
                        "Unable to continue listing systemd network directory " +
                        network_directory.string() + ": " + directory_error.message());
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> resolver_replacements;
    if (!system.dns_server.empty())
        resolver_replacements.emplace_back("192.168.0.1", system.dns_server);
    if (!system.domain_name.empty())
        resolver_replacements.emplace_back("<Your Domain Name>", system.domain_name);
    if (!resolver_replacements.empty())
    {
        (void)replace_file_placeholders(rootfs / "etc" / "resolv.conf", resolver_replacements);
    }
}

bool is_default_hosts_file(const std::filesystem::path &path, const std::string &hostname)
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
        if ((tokens.size() == 2 || tokens.size() == 3) && tokens[0] == "127.0.0.1" &&
            tokens[1] == "localhost" && (tokens.size() == 2 || tokens[2] == hostname))
        {
            has_ipv4_localhost = true;
        }
        else if (tokens.size() == 2 && tokens[0] == "::1" && tokens[1] == "localhost")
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
void write_system_configuration(const std::filesystem::path &rootfs, const core::BuildPlan &plan)
{
    const std::filesystem::path canonical_rootfs = std::filesystem::weakly_canonical(rootfs);
    if (canonical_rootfs == canonical_rootfs.root_path())
        throw std::runtime_error(
            "Refusing to write target system configuration into the host root directory.");

    const core::SystemConfig &system = plan.system;
    const std::string hostname = system.hostname.empty() ? "lfs" : system.hostname;
    const std::string timezone = system.timezone.empty() ? "UTC" : system.timezone;
    const std::string locale = system.locale.empty() ? "C.UTF-8" : system.locale;
    const std::string keymap = system.keymap.empty() ? "us" : system.keymap;
    const std::string root_device = system.root_device.empty() ? "/dev/sda2" : system.root_device;
    const std::string root_fstype = system.root_fstype.empty() ? "ext4" : system.root_fstype;
    const std::filesystem::path timezone_relative(timezone);
    if (timezone_relative.is_absolute() ||
        std::any_of(timezone_relative.begin(), timezone_relative.end(),
                    [](const std::filesystem::path &part) { return part == ".."; }))
        throw std::runtime_error("Configured timezone must be a relative zoneinfo path.");
    const std::filesystem::path zoneinfo =
        rootfs / "usr" / "share" / "zoneinfo" / timezone_relative;
    if (std::any_of(hostname.begin(), hostname.end(),
                    [](unsigned char ch) { return !std::isalnum(ch) && ch != '-' && ch != '.'; }))
        throw std::runtime_error(
            "Configured hostname must contain only letters, digits, dots, and hyphens.");
    for (const auto &[value, name] :
         {std::pair<std::string_view, std::string_view>{hostname, "hostname"},
          {timezone, "timezone"},
          {locale, "locale"},
          {keymap, "keymap"},
          {root_device, "root device"},
          {root_fstype, "root filesystem type"},
          {system.network_device, "network device"},
          {system.ip_address, "IP address"},
          {system.gateway, "gateway"},
          {system.dns_server, "DNS server"},
          {system.domain_name, "domain name"}})
    {
        if (value.find_first_of("\r\n") != std::string_view::npos)
            throw std::runtime_error("Configured " + std::string(name) + " must be single-line.");
    }

    const std::filesystem::path etc = rootfs / "etc";
    write_file_if_missing(etc / "hostname", hostname + "\n");
    write_file_if_missing(etc / "profile", "if [ -d /etc/profile.d ]; then\n"
                                           "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                                           "    if [ -r \"$_alfs_profile\" ]; then\n"
                                           "      . \"$_alfs_profile\" || true\n"
                                           "    fi\n"
                                           "  done\n"
                                           "  unset _alfs_profile\n"
                                           "fi\n");

    const std::filesystem::path hosts = etc / "hosts";
    const std::string hosts_contents = "127.0.0.1 localhost\n"
                                       "127.0.1.1 " +
                                       hostname +
                                       "\n"
                                       "::1 localhost\n";
    if (!has_path_entry(hosts))
        write_file_if_missing(hosts, hosts_contents);
    else
    {
        std::error_code status_error;
        const auto status = std::filesystem::symlink_status(hosts, status_error);
        if (status_error)
            throw std::runtime_error("Unable to inspect hosts file " + hosts.string() + ": " +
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
    write_file_if_missing(etc / "os-release",
                          "NAME=" + os_release_quoted(plan.distro_name) + "\n" +
                              "ID=" + release_id(plan.distro_name) + "\n" + "PRETTY_NAME=" +
                              os_release_quoted(plan.distro_name + " (" + plan.profile + ")") +
                              "\n");
    write_file_if_missing(
        etc / "lsb-release",
        "DISTRIB_ID=" + os_release_quoted(plan.distro_name) + "\n" +
            "DISTRIB_RELEASE=\"rolling\"\n" +
            "DISTRIB_CODENAME=" + os_release_quoted(plan.profile) + "\n" + "DISTRIB_DESCRIPTION=" +
            os_release_quoted(plan.distro_name + " (" + plan.profile + ")") + "\n");
    write_file_if_missing(etc / "shells", "/bin/sh\n"
                                          "/bin/bash\n");
    write_file_if_missing(etc / "inputrc", "set bell-style none\n"
                                           "set meta-flag on\n"
                                           "set input-meta on\n"
                                           "set convert-meta off\n"
                                           "set output-meta on\n"
                                           "set completion-ignore-case on\n");
    write_file_if_missing(
        etc / "fstab",
        "# file system  mount-point  type     options                 dump fsck\n" +
            fstab_field(root_device) + "  /         " + fstab_field(root_fstype) +
            "  defaults                1    1\n" +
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
            std::filesystem::path("/usr/share/zoneinfo") / timezone_relative, localtime);
    }
    apply_systemd_network_overrides(rootfs, plan);
}

bool is_kernel_node(const core::PackageNode &node)
{
    return node.xml_id == "ch-bootable-kernel" || node.node_id == "ch-bootable-kernel" ||
           node.node_id.ends_with(":ch-bootable-kernel");
}

bool is_make_command(std::string_view command)
{
    const size_t first = command.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return false;
    const std::string_view trimmed = command.substr(first);
    return trimmed.starts_with("make") &&
           (trimmed.size() == 4 || std::isspace(static_cast<unsigned char>(trimmed[4])));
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
    while (!normalized_string.empty() && normalized_string.back() == '/')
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
    return path == "/sources" || path.starts_with("/sources/") || path == "/tmp" ||
           path.starts_with("/tmp/");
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
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

/// @brief Loads the last valid UID/GID entry for each existing rootfs path.
///
/// @param ownership_log TSV file emitted by the sandbox ownership shim.
/// @param rootfs Target root filesystem used to filter stale entries.
/// @return Ownership entries keyed by normalized in-chroot path.
/// @throws std::runtime_error If a map row is malformed or cannot be read.
std::map<std::string, ArchiveOwnership>
load_ownership_map(const std::filesystem::path &ownership_log, const std::filesystem::path &rootfs)
{
    std::map<std::string, ArchiveOwnership> ownership;
    std::error_code status_error;
    const std::filesystem::file_status log_status =
        std::filesystem::symlink_status(ownership_log, status_error);
    if (status_error == std::errc::no_such_file_or_directory ||
        log_status.type() == std::filesystem::file_type::not_found)
        return ownership;
    if (status_error)
        throw std::runtime_error("Unable to inspect ownership map " + ownership_log.string() +
                                 ": " + status_error.message());
    if (!std::filesystem::is_regular_file(log_status))
        throw std::runtime_error("Ownership map is not a regular file: " + ownership_log.string());

    std::ifstream input(ownership_log);
    if (!input)
        throw std::runtime_error("Unable to read ownership map " + ownership_log.string());
    const std::filesystem::path canonical_rootfs = std::filesystem::weakly_canonical(rootfs);
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line))
    {
        ++line_number;
        const std::size_t uid_separator = line.find('\t');
        const std::size_t gid_separator = uid_separator == std::string::npos
                                              ? std::string::npos
                                              : line.find('\t', uid_separator + 1);
        if (uid_separator == std::string::npos || gid_separator == std::string::npos ||
            line.find('\t', gid_separator + 1) != std::string::npos)
            throw std::runtime_error("Malformed ownership map row " + std::to_string(line_number) +
                                     ".");

        ArchiveOwnership entry;
        if (!parse_decimal_id(
                std::string_view(line).substr(uid_separator + 1, gid_separator - uid_separator - 1),
                entry.uid) ||
            !parse_decimal_id(std::string_view(line).substr(gid_separator + 1), entry.gid))
            throw std::runtime_error("Invalid numeric ID in ownership map row " +
                                     std::to_string(line_number) + ".");

        const std::string path =
            normalize_archive_path(std::string_view(line).substr(0, uid_separator));
        if (path.empty() || is_excluded_ownership_path(path))
            continue;
        const std::filesystem::path relative_path = std::filesystem::path(path).relative_path();
        const std::filesystem::path target = rootfs / relative_path;
        std::error_code target_error;
        const std::filesystem::file_status target_status =
            std::filesystem::symlink_status(target, target_error);
        if (target_error == std::errc::no_such_file_or_directory ||
            target_status.type() == std::filesystem::file_type::not_found)
            continue;
        if (target_error)
            throw std::runtime_error("Unable to inspect ownership target " + target.string() +
                                     ": " + target_error.message());
        if (!std::filesystem::exists(target_status) && !std::filesystem::is_symlink(target_status))
            continue;

        std::error_code parent_error;
        const std::filesystem::path canonical_parent =
            std::filesystem::weakly_canonical(target.parent_path(), parent_error);
        if (parent_error)
            continue;
        const std::filesystem::path relative_parent =
            canonical_parent.lexically_relative(canonical_rootfs);
        if (relative_parent.empty() || *relative_parent.begin() == "..")
            continue;
        ownership.insert_or_assign(path, entry);
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading ownership map " + ownership_log.string());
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
void export_rootfs(const core::BuildPlan &plan, const std::filesystem::path &rootfs,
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
    const ArchiveAccountNames account_names = load_archive_account_names(rootfs);

    const fs::path staging_dir =
        output_file.parent_path() /
        (".alfs-output-" + std::to_string(static_cast<long long>(getpid())));
    if (fs::exists(staging_dir))
        throw std::runtime_error("Temporary output path already exists: " + staging_dir.string());
    if (mkdir(staging_dir.c_str(), S_IRWXU) != 0)
        throw std::runtime_error("Unable to create temporary output directory: " +
                                 std::string(std::strerror(errno)));
    const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
    const nlohmann::json metadata = {{"schema_version", plan.schema_version},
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
    try
    {
        // Owners come from the rootless ownership map (0:0 otherwise),
        // names from the target's own passwd and group files.
        const auto owner_of = [&](const std::string &path)
        {
            ArchiveEntryOwner owner;
            if (const auto recorded = ownership.find(path); recorded != ownership.end())
            {
                owner.uid = recorded->second.uid;
                owner.gid = recorded->second.gid;
            }
            if (const auto user = account_names.users.find(owner.uid);
                user != account_names.users.end())
                owner.uname = user->second;
            if (const auto group = account_names.groups.find(owner.gid);
                group != account_names.groups.end())
                owner.gname = group->second;
            return owner;
        };
        const auto excluded = [](const std::string &path)
        {
            return path == "/sources" || path == "/var/lib/alfs/lock" ||
                   path == "/var/lib/alfs/overlay";
        };
        TarWriter writer(temporary_file, ArchiveCompression::Zstd);
        writer.add_tree(rootfs, ".", excluded, owner_of);
        writer.add_path(metadata_path, "ALFS-BUILD.json", ArchiveEntryOwner{});
        writer.close();
    }
    catch (...)
    {
        std::error_code cleanup_error;
        fs::remove_all(staging_dir, cleanup_error);
        throw;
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
void prepare_node_artifacts(const core::PackageNode &node, const BuildOptions &options)
{
    std::map<std::string, std::vector<const core::SourceArtifact *>> artifact_references;
    for (const core::SourceArtifact &artifact : node.artifacts)
    {
        if (artifact.filename.empty())
        {
            continue;
        }
        if (artifact.filename.find("..") != std::string::npos ||
            artifact.filename.find('/') != std::string::npos)
        {
            throw std::runtime_error("Unsafe source artifact filename: " + artifact.filename);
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
                throw std::runtime_error("Source artifact is not a regular file: " +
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
            const std::filesystem::path prefetched_path = options.source_cache_dir / filename;
            std::error_code prefetched_error;
            const bool prefetched_exists =
                std::filesystem::is_regular_file(prefetched_path, prefetched_error) &&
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
                    copy_file_atomically(prefetched_path, destination,
                                         destination.string() + ".part");
                    std::cout << "[CACHE] Using prefetched " << filename << '\n' << std::flush;
                    continue;
                }
                std::cout << "[CACHE] Ignoring checksum-invalid prefetched " << filename << " ("
                          << invalid_reason << ")\n"
                          << std::flush;
            }
        }

        if (!options.cache_dir.empty())
        {
            const std::filesystem::path cache_path = options.cache_dir / filename;
            std::error_code cache_status_error;
            const auto cache_status =
                std::filesystem::symlink_status(cache_path, cache_status_error);
            if (cache_status_error && cache_status_error != std::errc::no_such_file_or_directory)
            {
                throw std::runtime_error("Unable to inspect cached source " + cache_path.string() +
                                         ": " + cache_status_error.message());
            }

            const bool cache_entry_exists =
                !cache_status_error && cache_status.type() != std::filesystem::file_type::not_found;
            if (cache_entry_exists)
            {
                std::string invalid_reason;
                std::error_code regular_file_error;
                if (!std::filesystem::is_regular_file(cache_path, regular_file_error))
                {
                    invalid_reason = regular_file_error ? regular_file_error.message()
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
                        throw std::runtime_error("Unable to remove invalid cached source " +
                                                 cache_path.string() + ": " +
                                                 remove_error.message());
                    }
                    std::cout << "[CACHE] Invalid cached " << filename << " (" << invalid_reason
                              << "); downloading fresh\n"
                              << std::flush;
                }
                else
                {
                    copy_file_atomically(cache_path, destination, destination.string() + ".part");
                    std::cout << "[CACHE] Using cached " << filename << "\n" << std::flush;
                    continue;
                }
            }
        }

        const auto source_reference = std::find_if(references.begin(), references.end(),
                                                   [](const core::SourceArtifact *artifact)
                                                   { return !artifact->url.empty(); });
        if (source_reference == references.end())
        {
            throw std::runtime_error("Missing source file with no download URL: " + filename);
        }

        missing_artifacts.push_back(filename);
        const std::filesystem::path part_path = destination.string() + ".part";
        std::error_code remove_error;
        std::filesystem::remove(part_path, remove_error);
        if (remove_error)
        {
            throw std::runtime_error("Unable to remove stale download " + part_path.string() +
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
    const size_t worker_count = std::min<size_t>(4, missing_artifacts.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (size_t worker_index = 0; worker_index < worker_count; ++worker_index)
    {
        workers.emplace_back(
            [&]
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
                    const auto source_reference =
                        std::find_if(references.begin(), references.end(),
                                     [](const core::SourceArtifact *artifact)
                                     { return !artifact->url.empty(); });
                    const std::filesystem::path destination = options.sources_dir / filename;
                    const std::filesystem::path part_path = destination.string() + ".part";
                    try
                    {
                        if (source_reference == references.end())
                        {
                            throw std::runtime_error("Missing source file with no download URL: " +
                                                     filename);
                        }
                        const std::vector<std::string> candidate_urls =
                            resolve_artifact_urls((*source_reference)->url, options.mirrors);
                        std::string last_candidate_error;
                        bool downloaded_any_candidate = false;
                        for (const std::string &candidate_url : candidate_urls)
                        {
                            try
                            {
                                download_artifact(node, **source_reference, candidate_url,
                                                  part_path, download_output_mutex, completed_count,
                                                  missing_artifacts.size());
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
                                    std::cout << "[FETCH] Mirror failed for " << filename
                                              << "; retrying upstream URL\n"
                                              << std::flush;
                                }
                            }
                        }
                        if (!downloaded_any_candidate)
                        {
                            throw std::runtime_error(last_candidate_error.empty()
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
                            const std::filesystem::path cache_path = options.cache_dir / filename;
                            copy_file_atomically(part_path, cache_path,
                                                 unique_cache_temporary_path(cache_path));
                        }
                        std::error_code rename_error;
                        std::filesystem::rename(part_path, destination, rename_error);
                        if (rename_error)
                        {
                            throw std::runtime_error("Unable to place downloaded source " +
                                                     filename + ": " + rename_error.message());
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
            std::filesystem::remove(options.sources_dir / (filename + ".part"), remove_error);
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
    : opts_(normalize_build_options(std::move(opts)))
    , jail_(opts_.rootfs_dir,
            opts_.target_mode == TargetMode::Live ? std::filesystem::path{}
                                                  : opts_.log_dir / "ownership-map.tsv",
            opts_.sources_dir, opts_.target_mode == TargetMode::Live)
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
        const int rc = jail_.run_in_context(core::ExecContext::ChrootRoot,
                                            "echo probe > /" + probe_file.string(), {},
                                            std::filesystem::path("/"), "", probe_log);
        jail_.set_overlay_mounts({});
        std::error_code error;
        const bool captured =
            std::filesystem::exists(probe.mounts().front().upper / probe_file, error);
        const bool leaked = std::filesystem::exists(opts_.rootfs_dir / probe_file, error);
        supported = rc == 0 && captured && !leaked;
        if (rc != 0)
            reason = "sandbox exit code " + std::to_string(rc) + ", see " + probe_log.string();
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

namespace
{
/// @brief Shell line that sources the chroot's `/etc/profile.d` scripts.
constexpr std::string_view kChrootProfileSource =
    "for _alfs_prof in /etc/profile.d/*.sh; do "
    "[ -r \"$_alfs_prof\" ] && . \"$_alfs_prof\"; done";

/// @brief EXIT trap that saves a step's exported variables and functions.
///
/// @details Exported shell functions (e.g. the Xorg pages' `as_root`) must
/// survive into later resume units as well, so `declare -fx` is appended.
constexpr std::string_view kEnvStateTrap =
    "trap '_alfs_rc=$?; export -p | while IFS= read -r _alfs_line; do "
    "case \"$_alfs_line\" in "
    "\"declare -\"*BASHOPTS=*|\"declare -\"*EUID=*|\"declare -\"*PPID=*|"
    "\"declare -\"*SHELLOPTS=*|\"declare -\"*UID=*|"
    "\"export BASHOPTS=\"*|\"export EUID=\"*|\"export PPID=\"*|"
    "\"export SHELLOPTS=\"*|\"export UID=\"*) ;; "
    "*) printf \"%s\\n\" \"$_alfs_line\" ;; "
    "esac; done > \"$_alfs_env_state\"; "
    "declare -fx >> \"$_alfs_env_state\" 2>/dev/null; "
    "exit \"$_alfs_rc\"' EXIT\n";

/// @brief Tells whether a context runs inside the target chroot.
/// @param context Execution context.
/// @return True for ChrootRoot and ChrootUnprivileged.
/// @throws None.
bool is_chroot_context(core::ExecContext context)
{
    return context == core::ExecContext::ChrootRoot ||
           context == core::ExecContext::ChrootUnprivileged;
}

/// @brief Tells whether `command[pos, pos + length)` is a whole shell word.
///
/// @param command Shell command text.
/// @param pos Start of the candidate word.
/// @param length Length of the candidate word.
/// @return True when shell separators (or the string ends) surround the word.
/// @throws None.
bool is_command_word(const std::string &command, std::size_t pos, std::size_t length)
{
    const bool left_boundary =
        pos == 0 || std::string(" \t\r\n;&|(").find(command[pos - 1]) != std::string::npos;
    const std::size_t word_end = pos + length;
    const bool right_boundary =
        word_end == command.size() ||
        std::string(" \t\r\n;&|)").find(command[word_end]) != std::string::npos;
    return left_boundary && right_boundary;
}

/// @brief Adds `--wrap-mode=nodownload` to every `meson setup` without a wrap mode.
/// @param command Shell command text.
/// @return Command that never lets meson download subprojects.
/// @throws None.
std::string disable_meson_downloads(std::string command)
{
    std::size_t pos = 0;
    while ((pos = command.find("meson setup", pos)) != std::string::npos)
    {
        if (!is_command_word(command, pos, 11))
        {
            pos += 11;
            continue;
        }
        const std::size_t limit = find_simple_command_end(command, pos);
        const std::string meson_segment = command.substr(pos, limit - pos);
        if (meson_segment.find("--wrap-mode") == std::string::npos &&
            meson_segment.find("wrap_mode=") == std::string::npos)
        {
            command.insert(pos + 11, " --wrap-mode=nodownload");
            pos += 33;
        }
        else
        {
            pos = limit;
        }
    }
    return command;
}

/// @brief Adds `-DFETCHCONTENT_FULLY_DISCONNECTED=ON` to every configuring `cmake` call.
/// @param command Shell command text.
/// @return Command that never lets CMake's FetchContent download.
/// @throws None.
std::string disable_cmake_downloads(std::string command)
{
    std::size_t pos = 0;
    while ((pos = command.find("cmake", pos)) != std::string::npos)
    {
        if (!is_command_word(command, pos, 5))
        {
            pos += 5;
            continue;
        }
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
        else
        {
            pos = limit;
        }
    }
    return command;
}

/// @brief Applies offline-safe meson/cmake flags to a chroot build command.
///
/// @param step Build step owning the command.
/// @param context Execution context of the package.
/// @param command Original command text.
/// @return Command with offline flags injected when applicable.
/// @throws None.
std::string apply_offline_build_wrapping(const core::BuildStep &step, core::ExecContext context,
                                         std::string command)
{
    if (step.role != core::CommandRole::Build || context == core::ExecContext::HostCrossUser)
    {
        return command;
    }
    return disable_cmake_downloads(disable_meson_downloads(std::move(command)));
}

/// @brief Returns the command as it runs: downloads staged offline, builds offline-wrapped.
///
/// @param step Build step owning the command.
/// @param node Package node owning the step.
/// @param command Original command text.
/// @return Command text to execute or display.
/// @throws std::runtime_error If a grouped download cannot be staged offline.
std::string effective_command(const core::BuildStep &step, const core::PackageNode &node,
                              const std::string &command)
{
    return step.resume_unit.starts_with("download:")
               ? stage_grouped_downloads_offline(command, node)
               : apply_offline_build_wrapping(step, node.context, command);
}

/// @brief Appends a command to a script on its own line.
/// @param script Script to extend.
/// @param command Command text.
/// @throws None.
void append_script(std::string &script, std::string_view command)
{
    if (!script.empty() && script.back() != '\n')
    {
        script.push_back('\n');
    }
    script.append(command);
}

/// @brief Runs a script in a `set -e` subshell whose failure is ignored.
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_script(const std::string &script)
{
    return "( set -e\n" + script + "\n) || true";
}

/// @brief Wraps a failure-tolerant step for a shared shell session.
///
/// @details The step still runs in a `set -e` subshell so its first failing
/// command ends it without failing the package, but its exported variables
/// are written out on exit and sourced back into the parent session, so
/// later steps keep settings such as XORG_PREFIX.
///
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_session_script(const std::string &script)
{
    return std::string("_alfs_af_env=$(mktemp \"${TMPDIR:-/tmp}/.alfs-af.XXXXXX\") || "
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
}

/// @brief Makes a step restore the environment of earlier units and save its own.
///
/// @param script Step script, possibly starting with @ref kChrootProfileSource.
/// @param env_state_source Lines that source the saved environment file.
/// @return Subshell script that loads and saves the environment.
/// @throws None.
std::string persist_step_environment(const std::string &script, const std::string &env_state_source)
{
    std::string body;
    if (script.starts_with(kChrootProfileSource))
    {
        body = kChrootProfileSource;
        append_script(body, env_state_source);
        append_script(body, kEnvStateTrap);
        std::string rest = script.substr(kChrootProfileSource.size());
        if (!rest.empty() && rest.front() == '\n')
        {
            rest.erase(rest.begin());
        }
        if (!rest.empty())
        {
            append_script(body, rest);
        }
    }
    else
    {
        body = env_state_source;
        append_script(body, kEnvStateTrap);
        append_script(body, script);
    }
    return "(\n" + body + "\n)";
}

/// @brief Finds the kernel `.config` that names the firmware to stage.
///
/// @param configured_kernel Configured host `.config`, if any.
/// @param primary_archive Kernel source archive, if any.
/// @param sources_dir Host sources directory holding the extracted tree.
/// @return Configured file, else the extracted tree's `.config` when present.
/// @throws None.
std::optional<std::filesystem::path>
kernel_firmware_config_path(const std::optional<std::filesystem::path> &configured_kernel,
                            const core::SourceArtifact *primary_archive,
                            const std::filesystem::path &sources_dir)
{
    if (configured_kernel)
    {
        return configured_kernel;
    }
    if (primary_archive == nullptr)
    {
        return std::nullopt;
    }
    const std::filesystem::path candidate =
        sources_dir / archive_stem(primary_archive->filename) / ".config";
    std::error_code candidate_error;
    if (std::filesystem::is_regular_file(candidate, candidate_error) && !candidate_error)
    {
        return candidate;
    }
    return std::nullopt;
}

/// @brief Removes the files of a package's previous install that no other package owns.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory holding legacy manifests.
/// @param node_id Package being reinstalled.
/// @param previous_manifest_path Manifest of the previous install.
/// @throws std::runtime_error If a manifest cannot be read or a file cannot be removed.
void remove_previous_install(const std::filesystem::path &rootfs,
                             const std::filesystem::path &log_dir, const std::string &node_id,
                             const std::filesystem::path &previous_manifest_path)
{
    const PackageManifest old_manifest = load_package_manifest(previous_manifest_path);
    std::set<std::string> protected_paths;
    for (const auto &[other_id, other] : load_package_manifests(rootfs, log_dir))
    {
        if (other_id == node_id)
        {
            continue;
        }
        for (const TrackedFile &tracked : other.second.files)
        {
            protected_paths.insert(tracked.path);
        }
    }
    const std::size_t removed = uninstall_package_manifest(old_manifest, rootfs, protected_paths);
    if (removed > 0)
    {
        std::cout << "[CLEAN] Removed " << removed << " previous files for " << node_id << '\n';
    }
}

/// @brief Lists the directories directly below @p directory.
/// @param directory Directory to scan.
/// @return Paths of its subdirectories.
/// @throws std::filesystem::filesystem_error If the directory cannot be read.
std::vector<std::filesystem::path> subdirectories(const std::filesystem::path &directory)
{
    std::vector<std::filesystem::path> result;
    for (const auto &entry : std::filesystem::directory_iterator(directory))
    {
        if (entry.is_directory())
        {
            result.push_back(entry.path());
        }
    }
    return result;
}

/// @brief Replaces any leftover source trees with a fresh extraction of an archive.
///
/// @param sources_dir Host sources directory.
/// @param archive Primary source archive of the package.
/// @return The single top-level directory the archive created.
/// @throws std::runtime_error If cleanup or extraction fails, or the archive
///         does not create exactly one top-level directory.
std::filesystem::path extract_fresh_source_tree(const std::filesystem::path &sources_dir,
                                                const core::SourceArtifact &archive)
{
    for (const std::filesystem::path &stale_directory : subdirectories(sources_dir))
    {
        std::error_code remove_error;
        std::filesystem::remove_all(stale_directory, remove_error);
        if (remove_error)
        {
            throw std::runtime_error("Unable to remove stale source tree " +
                                     stale_directory.string() + ": " + remove_error.message());
        }
    }

    std::set<std::string> existing_entries;
    for (const auto &entry : std::filesystem::directory_iterator(sources_dir))
    {
        existing_entries.insert(entry.path().filename().string());
    }
    try
    {
        extract_archive(sources_dir / archive.filename, sources_dir);
    }
    catch (const std::exception &error)
    {
        throw std::runtime_error("Unable to extract " + archive.filename + ": " + error.what());
    }

    std::vector<std::filesystem::path> new_directories;
    for (const auto &entry : std::filesystem::directory_iterator(sources_dir))
    {
        if (!existing_entries.contains(entry.path().filename().string()) && entry.is_directory())
        {
            new_directories.push_back(entry.path());
        }
    }
    if (new_directories.empty())
    {
        throw std::runtime_error("Unable to determine the extracted source directory for " +
                                 archive.filename + ".");
    }
    if (new_directories.size() > 1)
    {
        throw std::runtime_error("Archive " + archive.filename +
                                 " created multiple top-level directories; cannot select a "
                                 "source tree.");
    }
    return new_directories.front();
}

/// @brief Warns about files of a new manifest that another package installed before.
///
/// @param node_id Package just installed.
/// @param manifest Manifest of that package.
/// @param rootfs Target root filesystem.
/// @param log_dir Build log directory holding legacy manifests.
/// @throws std::runtime_error If a stored manifest cannot be read.
void warn_file_conflicts(const std::string &node_id, const PackageManifest &manifest,
                         const std::filesystem::path &rootfs, const std::filesystem::path &log_dir)
{
    std::unordered_map<std::string, std::string> existing_owners;
    for (const auto &[other_id, other] : load_package_manifests(rootfs, log_dir))
    {
        if (other_id == node_id)
        {
            continue;
        }
        for (const TrackedFile &other_file : other.second.files)
        {
            if (other_file.type == "file" || other_file.type == "symlink")
            {
                existing_owners[other_file.path] = other_id;
            }
        }
    }
    for (const TrackedFile &tracked : manifest.files)
    {
        if (tracked.type != "file" && tracked.type != "symlink")
        {
            continue;
        }
        if (tracked.type == "symlink" && (tracked.path == "/bin" || tracked.path == "/lib" ||
                                          tracked.path == "/lib64" || tracked.path == "/sbin"))
        {
            continue;
        }
        if (const auto owner = existing_owners.find(tracked.path); owner != existing_owners.end())
        {
            std::cerr << "[WARN] File conflict: " << tracked.path << " installed by " << node_id
                      << " overwrites file from " << owner->second << '\n';
        }
    }
}

/// @brief Resets the sandbox's overlay mounts when a package build ends.
struct OverlayMountReset
{
    NamespaceJail &jail;
    ~OverlayMountReset() { jail.set_overlay_mounts({}); }
};
} // namespace

/// @brief Per-node state of one `execute_plan` run.
struct Executor::NodeRun
{
    /// @brief Creates the state for one plan node.
    /// @param id Plan node identifier.
    /// @param plan_node Plan node.
    NodeRun(const std::string &id, const core::PackageNode &plan_node)
        : node_id(id)
        , node(plan_node)
    {
    }

    /// @brief Node with optimization flags applied, as hashed and executed.
    /// @return Optimized copy when flags apply, otherwise the plan node.
    [[nodiscard]] const core::PackageNode &effective() const
    {
        return optimized ? *optimized : node;
    }

    const std::string &node_id;
    const core::PackageNode &node;
    std::optional<core::PackageNode> optimized;
    bool kernel_node = false;
    bool run_tests = false;
    /// @brief Environment preamble of the node, or the plan's cross-toolchain one.
    std::string env_preamble;
    /// @brief Preamble that is part of the node hash (HostCrossUser only).
    std::string inherited_env;
    std::string node_hash;

    bool has_saved_state = false;
    nlohmann::json previous_state;
    bool dependency_rebuilt = false;
    bool tests_newly_enabled = false;
    bool force_reinstall = false;
    bool unchanged_completed = false;

    bool has_package_units = false;
    bool has_resume_units = false;
    /// @brief Checkpoint entry written while the node builds.
    nlohmann::json state;
    /// @brief First step that has to run; earlier resume units are complete.
    std::size_t first_invalid_step = 0;
    const core::SourceArtifact *primary_archive = nullptr;

    // Set while the node is installed for real.
    std::chrono::steady_clock::time_point start;
    std::uintmax_t rootfs_bytes_before = 0;
    std::filesystem::path package_log_path;
    std::filesystem::path workdir;
    std::map<std::string, std::string> env;
    std::optional<std::filesystem::path> extracted_source_dir;
    bool kernel_configuration_applied = false;
    std::optional<RootfsSnapshot> before_snapshot;
    std::optional<OverlayStaging> overlay_staging;
};

/// @brief One run of `execute_plan`: the shared state and its phases.
///
/// @details The phases run in order: host requirements, target preparation
/// (Chapter 4 bootstrap), the package loop (per node: chroot setup, system
/// configuration, resume decision, then dry-run listing or installation),
/// and finishing (strip, export).
class Executor::PlanRun
{
public:
    /// @brief Loads the checkpoint and installed database for a validated plan.
    ///
    /// @param executor Executor whose options and sandbox are used.
    /// @param plan Validated build plan.
    /// @throws std::runtime_error If the kernel config, checkpoint, or
    ///         optimization blacklist is invalid.
    PlanRun(Executor &executor, const core::BuildPlan &plan);

    /// @brief Runs every phase.
    /// @return True when all build steps and the final export succeed.
    /// @throws std::runtime_error If a required filesystem operation fails.
    bool execute();

private:
    /// @brief Result of building one plan node.
    enum class NodeOutcome
    {
        Continue,
        Break,
        Failed
    };

    bool check_host_requirements();
    bool prepare_target();
    NodeOutcome build_node(const std::string &node_id);
    bool prepare_chroot_stage();
    void prepare_system_configuration();
    void evaluate_node(NodeRun &run) const;
    void start_node_state(NodeRun &run) const;
    void print_dry_run_node(const NodeRun &run) const;
    void stage_kernel_firmware(const NodeRun &run, bool dry_run) const;
    bool install_node(NodeRun &run);
    void begin_file_tracking(NodeRun &run);
    void prepare_source_tree(NodeRun &run) const;
    std::string compose_step_script(NodeRun &run, const core::BuildStep &step) const;
    bool run_package_session(NodeRun &run);
    bool run_resume_units(NodeRun &run, bool persist_environment);
    std::optional<PackageManifest> finish_file_tracking(NodeRun &run);
    void store_manifest(const NodeRun &run, const PackageManifest &manifest,
                        const std::filesystem::path &previous_manifest_path) const;
    std::int64_t record_package_metrics(NodeRun &run) const;
    void persist_node_state(const NodeRun &run);
    void persist_unit(NodeRun &run, const core::BuildStep &step, const std::string &status);
    void save_progress();
    bool finish();

    Executor &executor_;
    BuildOptions &opts_;
    NamespaceJail &jail_;
    const core::BuildPlan &plan_;
    std::optional<std::filesystem::path> configured_kernel_;
    std::filesystem::path checkpoint_path_;
    BuildCheckpoint progress_;
    InstalledDatabase installed_database_;
    SnapshotScope snapshot_scope_{};
    /// @brief Separately mounted system trees below the rootfs that get overlays too.
    std::vector<std::string> overlay_submounts_;
    std::optional<OptimizationPolicy> optimization_policy_;
    std::string effective_test_level_;
    bool dry_run_chroot_setup_logged_ = false;
    std::set<std::string> rebuilt_nodes_;
};

Executor::PlanRun::PlanRun(Executor &executor, const core::BuildPlan &plan)
    : executor_(executor)
    , opts_(executor.opts_)
    , jail_(executor.jail_)
    , plan_(plan)
    , checkpoint_path_(executor.opts_.log_dir / "build-state.json")
{
    if (!plan_.system.kernel_config.empty())
    {
        configured_kernel_ =
            std::filesystem::absolute(plan_.system.kernel_config).lexically_normal();
        if (!std::filesystem::is_regular_file(*configured_kernel_))
        {
            throw std::runtime_error(
                "Configured kernel .config file does not exist or is not a regular file: " +
                configured_kernel_->string());
        }
    }
    if (opts_.resume)
    {
        progress_ =
            load_build_checkpoint(checkpoint_path_, opts_.rootfs_dir, opts_.sources_dir, plan_);
    }
    if (opts_.skip_setup)
    {
        progress_.host_requirements_passed = true;
        progress_.bootstrap_completed = true;
        progress_.chroot_setup_completed = true;
    }
    if (!opts_.dry_run)
    {
        installed_database_ = load_installed_database(opts_.rootfs_dir);
        if (const std::size_t migrated = migrate_legacy_manifests(opts_.rootfs_dir, opts_.log_dir))
        {
            std::cout << "[MIGRATE] Moved " << migrated << " package manifests into "
                      << manifest_store_directory(opts_.rootfs_dir).string() << '\n';
        }
    }
    snapshot_scope_ = snapshot_scope_for(opts_.target_mode == TargetMode::Live);
    if (!opts_.dry_run && opts_.track_files && opts_.tracking_method != TrackingMethod::Snapshot)
    {
        std::ifstream mountinfo_stream("/proc/self/mountinfo");
        const std::string mountinfo((std::istreambuf_iterator<char>(mountinfo_stream)),
                                    std::istreambuf_iterator<char>());
        std::error_code canonical_error;
        const std::filesystem::path canonical_rootfs =
            std::filesystem::weakly_canonical(opts_.rootfs_dir, canonical_error);
        overlay_submounts_ = overlay_submount_points(
            canonical_error ? opts_.rootfs_dir : canonical_rootfs, opts_.sources_dir, mountinfo);
    }
    optimization_policy_.emplace(opts_);
    effective_test_level_ =
        opts_.test_level == "none" && opts_.run_tests ? "all" : opts_.test_level;
}

bool Executor::PlanRun::execute()
{
    if (!check_host_requirements() || !prepare_target())
    {
        return false;
    }
    for (const std::string &node_id : plan_.execution_order)
    {
        switch (build_node(node_id))
        {
        case NodeOutcome::Continue:
            break;
        case NodeOutcome::Break:
            return true;
        case NodeOutcome::Failed:
            return false;
        }
    }
    return finish();
}

/// @brief Saves the whole checkpoint.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::save_progress()
{
    save_build_progress(checkpoint_path_, opts_.rootfs_dir, opts_.sources_dir, plan_, progress_);
}

/// @brief Runs the plan's host requirements script unless it already passed.
/// @return False when the host does not meet the requirements.
/// @throws std::runtime_error If the script cannot be started.
bool Executor::PlanRun::check_host_requirements()
{
    if (opts_.skip_setup)
    {
        std::cout << "[SKIP] Initial setup for existing target system\n";
        return true;
    }
    if (progress_.host_requirements_passed)
    {
        std::cout << "[SKIP]  Host requirements check already passed\n";
        return true;
    }
    std::cout << "[CHECK] Running " << plan_.host_requirements_book
              << " host requirements script\n";
    const auto result = alfs::parser::HostRequirements::run_script(plan_.host_requirements_script);
    std::cout << result.output;
    if (!result.passed)
    {
        std::cerr << "[ERROR] Host requirements check failed; build cannot continue\n";
        return false;
    }
    progress_.host_requirements_passed = true;
    return true;
}

/// @brief Creates the build directories and runs the Chapter 4 directory setup.
/// @return False when a bootstrap command fails.
/// @throws std::runtime_error If a directory or the checkpoint cannot be written.
bool Executor::PlanRun::prepare_target()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup)
        {
            for (const std::string &command : plan_.bootstrap_layout_commands)
            {
                std::cout << "[DRY-RUN BOOTSTRAP] " << command << "\n";
            }
        }
        return true;
    }
    std::filesystem::create_directories(opts_.rootfs_dir);
    std::filesystem::create_directories(opts_.sources_dir);
    std::filesystem::create_directories(opts_.log_dir);
    std::filesystem::create_directories(opts_.log_dir / "packages");
    if (!opts_.cache_dir.empty())
    {
        std::filesystem::create_directories(opts_.cache_dir);
    }
    save_progress();
    if (progress_.bootstrap_completed)
    {
        return true;
    }

    if (chmod(opts_.sources_dir.c_str(), S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX) != 0)
    {
        throw std::runtime_error("Unable to set writable sticky permissions on " +
                                 opts_.sources_dir.string() + ": " + std::strerror(errno));
    }
    for (const std::string &command : plan_.bootstrap_layout_commands)
    {
        std::cout << "[BOOTSTRAP] " << command << "\n";
        const int rc = jail_.run_in_context(core::ExecContext::HostCrossUser, command, {},
                                            opts_.rootfs_dir, plan_.host_cross_env_script);
        if (rc != 0)
        {
            std::cerr << "[ERROR] Chapter 4 directory setup failed with exit code " << rc << "\n";
            return false;
        }
    }
    progress_.bootstrap_completed = true;
    save_progress();
    return true;
}

/// @brief Builds, skips, or lists one plan node.
/// @param node_id Plan node identifier.
/// @return Whether to continue, stop at the breakpoint, or fail the run.
/// @throws std::runtime_error If a filesystem operation fails.
Executor::PlanRun::NodeOutcome Executor::PlanRun::build_node(const std::string &node_id)
{
    if (!opts_.break_at.empty() && node_id == opts_.break_at)
    {
        if (opts_.dry_run)
        {
            std::cout << "[DRY-RUN BREAK] Stopping before " << node_id << '\n';
        }
        else
        {
            save_progress();
            std::cout << "[BREAK] Stopping before " << node_id << " as requested\n";
        }
        return NodeOutcome::Break;
    }

    NodeRun run(node_id, plan_.nodes.at(node_id));
    const core::PackageNode &node = run.node;
    if (node.context != core::ExecContext::HostCrossUser && !prepare_chroot_stage())
    {
        return NodeOutcome::Failed;
    }
    if (is_kernel_node(node))
    {
        prepare_system_configuration();
    }

    evaluate_node(run);
    if (opts_.resume && run.unchanged_completed && !run.dependency_rebuilt && !run.force_reinstall)
    {
        std::cout << "[SKIP]  " << node.node_id << " already completed\n";
        if (!opts_.dry_run)
        {
            record_installed_package(opts_.rootfs_dir, installed_database_, plan_, run.effective(),
                                     run.node_hash, opts_.explicit_install_packages, true);
        }
        return NodeOutcome::Continue;
    }

    rebuilt_nodes_.insert(node_id);
    std::cout << "[" << (run.has_saved_state ? "REBUILD" : "BUILD") << "] " << node.node_id << " ("
              << node.name << ")\n";
    start_node_state(run);
    if (!opts_.dry_run)
    {
        persist_node_state(run);
    }
    // Grouped pages (package:<member> units) unpack every member themselves
    // inside their loop (tar -xf $package / $file / $longpackage, ...), so no
    // single primary archive is extracted.
    if (!run.has_package_units)
    {
        run.primary_archive = select_primary_archive(node, node.artifacts);
    }
    if (opts_.dry_run)
    {
        print_dry_run_node(run);
        return NodeOutcome::Continue;
    }
    prepare_node_artifacts(node, opts_);
    return install_node(run) ? NodeOutcome::Continue : NodeOutcome::Failed;
}

/// @brief Runs the Chapter 7 chroot setup and the optional temporary-system snapshot once.
/// @return False when a chroot setup command fails.
/// @throws std::runtime_error If the checkpoint or snapshot cannot be written.
bool Executor::PlanRun::prepare_chroot_stage()
{
    if (opts_.dry_run)
    {
        if (!opts_.skip_setup && !dry_run_chroot_setup_logged_)
        {
            for (const std::string &command : plan_.chroot_setup_commands)
            {
                std::cout << "[DRY-RUN CHROOT-SETUP] " << command << "\n";
            }
            dry_run_chroot_setup_logged_ = true;
        }
    }
    else if (!progress_.chroot_setup_completed)
    {
        for (const std::string &command : plan_.chroot_setup_commands)
        {
            const int rc = jail_.run_in_context(core::ExecContext::ChrootRoot, command, {},
                                                std::filesystem::path("/"));
            if (rc != 0)
            {
                std::cerr << "[ERROR] Chapter 7 chroot setup failed with exit code " << rc << "\n";
                return false;
            }
        }
        progress_.chroot_setup_completed = true;
        save_progress();
    }

    if (!opts_.save_temp_system || progress_.temp_system_saved)
    {
        return true;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SNAPSHOT] Saving temporary system archive to "
                  << opts_.temp_system_output << '\n';
        progress_.temp_system_saved = true;
        return true;
    }
    std::cout << "[SNAPSHOT] Saving temporary system archive to " << opts_.temp_system_output
              << "...\n";
    export_rootfs(plan_, opts_.rootfs_dir, opts_.temp_system_output,
                  opts_.log_dir / "ownership-map.tsv");
    progress_.temp_system_saved = true;
    save_progress();
    return true;
}

/// @brief Writes the Chapter 9-10 system configuration before the kernel builds.
/// @throws std::runtime_error If a configuration file cannot be written.
void Executor::PlanRun::prepare_system_configuration()
{
    if (progress_.system_config_completed)
    {
        return;
    }
    if (opts_.dry_run)
    {
        std::cout << "[DRY-RUN SYSTEM-CONFIG] Prepare Chapter 9-10 files in " << opts_.rootfs_dir
                  << "\n";
        return;
    }
    write_system_configuration(opts_.rootfs_dir, plan_);
    progress_.system_config_completed = true;
    save_progress();
}

/// @brief Computes the node's effective form, hash, and resume decision inputs.
/// @param run Node state to fill.
/// @throws None.
void Executor::PlanRun::evaluate_node(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    run.optimized = optimization_policy_->apply(node);
    run.run_tests = should_run_tests_for_node(run.effective(), effective_test_level_);
    run.kernel_node = is_kernel_node(node);

    const auto saved_node = progress_.packages.find(run.node_id);
    run.has_saved_state = saved_node != progress_.packages.end();
    run.previous_state = run.has_saved_state ? saved_node.value() : nlohmann::json::object();
    run.dependency_rebuilt =
        opts_.cascade_rebuild &&
        std::any_of(node.resolved_dependencies.begin(), node.resolved_dependencies.end(),
                    [&](const std::string &dependency)
                    { return rebuilt_nodes_.contains(dependency); });
    run.tests_newly_enabled =
        run.has_saved_state && !run.previous_state.value("run_tests", false) && run.run_tests;
    run.force_reinstall =
        std::find(opts_.reinstall_packages.begin(), opts_.reinstall_packages.end(), run.node_id) !=
        opts_.reinstall_packages.end();
    run.env_preamble = node.env_preamble.empty() ? plan_.host_cross_env_script : node.env_preamble;
    run.inherited_env =
        node.context == core::ExecContext::HostCrossUser ? run.env_preamble : std::string{};
    run.node_hash = run.effective().compute_node_hash(run.inherited_env);
    run.unchanged_completed =
        run.has_saved_state && run.previous_state.value("status", std::string{}) == "completed" &&
        run.previous_state.value("node_hash", std::string{}) == run.node_hash &&
        run.previous_state.value("run_tests", false) == run.run_tests;

    run.has_package_units =
        std::any_of(node.steps.begin(), node.steps.end(), [](const core::BuildStep &step)
                    { return step.resume_unit.starts_with("package:"); });
    run.has_resume_units =
        std::any_of(node.steps.begin(), node.steps.end(),
                    [](const core::BuildStep &step) { return !step.resume_unit.empty(); });
}

/// @brief Starts the node's checkpoint entry and finds the first step to run.
///
/// @details With resume units, the first step is the first unit that is not
/// recorded as completed with its current hash; a dependency rebuild, newly
/// enabled tests, or a forced reinstall restart from the first unit.
///
/// @param run Node state to update.
/// @throws None.
void Executor::PlanRun::start_node_state(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    run.state = run.previous_state;
    if (!run.state.is_object())
    {
        run.state = nlohmann::json::object();
    }
    if (!run.state.contains("units") || !run.state["units"].is_object())
    {
        run.state["units"] = nlohmann::json::object();
    }
    if (!run.state.contains("subpackages") || !run.state["subpackages"].is_object())
    {
        run.state["subpackages"] = nlohmann::json::object();
    }
    run.state["status"] = "building";
    run.state["node_hash"] = run.node_hash;
    run.state["run_tests"] = run.run_tests;

    run.first_invalid_step = node.steps.size();
    if (!run.has_resume_units)
    {
        return;
    }
    const auto &saved_units = run.state["units"];
    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const auto &step = node.steps[step_index];
        if (step.resume_unit.empty())
        {
            continue;
        }
        const std::string step_hash = run.effective().compute_step_hash(step, run.inherited_env);
        const bool unit_is_complete =
            saved_units.contains(step.resume_unit) &&
            saved_units.at(step.resume_unit).value("status", std::string{}) == "completed" &&
            saved_units.at(step.resume_unit).value("node_hash", std::string{}) == step_hash;
        if (!unit_is_complete)
        {
            run.first_invalid_step = step_index;
            break;
        }
    }
    if (run.dependency_rebuilt || run.tests_newly_enabled || run.force_reinstall)
    {
        const auto first_unit =
            std::find_if(node.steps.begin(), node.steps.end(),
                         [&](const core::BuildStep &step)
                         {
                             return run.has_package_units ? step.resume_unit.starts_with("package:")
                                                          : !step.resume_unit.empty();
                         });
        if (first_unit != node.steps.end())
        {
            run.first_invalid_step =
                std::min(run.first_invalid_step,
                         static_cast<std::size_t>(std::distance(node.steps.begin(), first_unit)));
        }
    }
}

/// @brief Prints the commands a node would run, without running them.
/// @param run Evaluated node state.
/// @throws std::runtime_error If a grouped download or firmware list is invalid.
void Executor::PlanRun::print_dry_run_node(const NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    if (run.primary_archive)
    {
        std::cout << "[DRY-RUN EXTRACT] tar -xf "
                  << (opts_.sources_dir / run.primary_archive->filename).string() << " -C "
                  << opts_.sources_dir.string() << "\n";
    }
    bool kernel_config_logged = false;
    const std::string kernel_tree =
        run.primary_archive
            ? (opts_.sources_dir / archive_stem(run.primary_archive->filename)).string()
            : std::string("extracted kernel tree");
    const auto log_kernel_configuration = [&]
    {
        if (!run.kernel_node || kernel_config_logged)
        {
            return;
        }
        if (configured_kernel_)
        {
            std::cout << "[DRY-RUN KERNEL-CONFIG] Copy " << configured_kernel_->string() << " to "
                      << (std::filesystem::path(kernel_tree) / ".config").string()
                      << " and run make olddefconfig\n";
        }
        else
        {
            std::cout << "[DRY-RUN KERNEL-CONFIG] Run make defconfig in " << kernel_tree << "\n";
        }
        kernel_config_logged = true;
    };
    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const auto &step = node.steps[step_index];
        if (run.has_resume_units && !step.resume_unit.empty() &&
            step_index < run.first_invalid_step)
        {
            std::cout << "  [SKIP] " << step.resume_unit << " already completed\n";
            continue;
        }
        for (const auto &command : step.commands)
        {
            const std::string display_command = effective_command(step, node, command);
            const bool kernel_make = run.kernel_node && is_make_command(display_command);
            const bool mrproper = display_command.find("mrproper") != std::string::npos;
            if (kernel_make && !mrproper)
            {
                log_kernel_configuration();
            }
            std::cout << "  $ " << display_command << "\n";
            if (kernel_make && mrproper)
            {
                log_kernel_configuration();
            }
        }
    }
    if (run.kernel_node)
    {
        stage_kernel_firmware(run, true);
    }
}

/// @brief Stages the firmware files the kernel configuration builds in.
/// @param run Kernel node state.
/// @param dry_run Whether to only print what would be staged.
/// @throws std::runtime_error If the firmware cannot be found or copied.
void Executor::PlanRun::stage_kernel_firmware(const NodeRun &run, bool dry_run) const
{
    const auto config_path =
        kernel_firmware_config_path(configured_kernel_, run.primary_archive, opts_.sources_dir);
    if (!config_path)
    {
        return;
    }
    const ExtraFirmwareConfig firmware_config = parse_extra_firmware_config(*config_path);
    FirmwareStagingOptions firmware_options;
    firmware_options.rootfs_dir = opts_.rootfs_dir;
    firmware_options.source_cache_dir = opts_.source_cache_dir;
    firmware_options.dry_run = dry_run;
    ensure_kernel_firmware(firmware_config, firmware_options);
}

/// @brief Builds and installs one node, tracking its files and recording the result.
/// @param run Evaluated node state.
/// @return False when a package command fails.
/// @throws std::runtime_error If a filesystem, tracking, or export operation fails.
bool Executor::PlanRun::install_node(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    run.rootfs_bytes_before =
        rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
    run.start = std::chrono::steady_clock::now();
    run.package_log_path =
        opts_.log_dir / "packages" / (sanitize_package_id(node.node_id) + ".log");
    {
        std::ofstream package_log(run.package_log_path, std::ios::trunc);
        if (!package_log)
        {
            throw std::runtime_error("Unable to create package log " +
                                     run.package_log_path.string() + ".");
        }
    }
    run.workdir = node.context == core::ExecContext::HostCrossUser
                      ? opts_.sources_dir
                      : std::filesystem::path("/sources");
    const std::filesystem::path previous_manifest_path =
        find_package_manifest(opts_.rootfs_dir, opts_.log_dir, node.node_id);
    if ((!run.has_resume_units || run.first_invalid_step == 0) && !previous_manifest_path.empty())
    {
        remove_previous_install(opts_.rootfs_dir, opts_.log_dir, node.node_id,
                                previous_manifest_path);
    }
    if (run.kernel_node)
    {
        stage_kernel_firmware(run, false);
    }

    // Whatever happens below, later sandbox runs use the plain rootfs.
    const OverlayMountReset overlay_mount_reset{jail_};
    begin_file_tracking(run);
    prepare_source_tree(run);

    const bool persist_environment = run.has_resume_units && node.steps.size() > 1;
    std::optional<ScopedEnvStateFile> env_state_cleanup_guard;
    if (persist_environment)
    {
        env_state_cleanup_guard.emplace(opts_.sources_dir /
                                        (".alfs-env-" + sanitize_package_id(node.node_id) + ".sh"));
    }
    const bool succeeded = run.has_resume_units ? run_resume_units(run, persist_environment)
                                                : run_package_session(run);
    if (!succeeded)
    {
        return false;
    }

    if (run.extracted_source_dir)
    {
        std::error_code cleanup_error;
        std::filesystem::remove_all(*run.extracted_source_dir, cleanup_error);
        if (cleanup_error)
        {
            throw std::runtime_error("Package succeeded, but source cleanup failed for " +
                                     run.extracted_source_dir->string() + ": " +
                                     cleanup_error.message());
        }
    }
    const std::optional<PackageManifest> manifest = finish_file_tracking(run);
    if (manifest)
    {
        store_manifest(run, *manifest, previous_manifest_path);
        // The manifest is saved; the journal is no longer needed.
        if (run.overlay_staging)
        {
            run.overlay_staging->discard();
        }
    }
    const auto elapsed_seconds = record_package_metrics(run);
    std::cout << "[OK]    " << node.node_id << " finished in " << elapsed_seconds << "s\n";
    run.state["status"] = "completed";
    persist_node_state(run);
    record_installed_package(opts_.rootfs_dir, installed_database_, plan_, run.effective(),
                             run.node_hash, opts_.explicit_install_packages, false);
    return true;
}

/// @brief Starts capturing the files a chroot package installs.
///
/// @details Uses overlay layers when they work, otherwise a rootfs snapshot.
/// An interrupted overlay install is merged first; a resumed package keeps
/// the tracking method its earlier steps used.
///
/// @param run Node state; receives the overlay staging or the snapshot.
/// @throws std::runtime_error If overlays were requested but do not work.
void Executor::PlanRun::begin_file_tracking(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    if (!opts_.track_files || !is_chroot_context(node.context))
    {
        return;
    }
    OverlayStaging staging(overlay_staging_directory(opts_.rootfs_dir, node.node_id),
                           opts_.rootfs_dir, overlay_submounts_);
    if (staging.merge_pending())
    {
        std::cout << "[MERGE] Finishing the interrupted install of " << node.node_id << '\n';
        (void)staging.merge();
    }
    // Resuming means completed units are being skipped, not merely that the
    // first unit comes after some unit-less steps.
    const bool resuming_inside_package =
        run.has_resume_units &&
        std::any_of(node.steps.begin(),
                    node.steps.begin() + static_cast<std::ptrdiff_t>(
                                             std::min(run.first_invalid_step, node.steps.size())),
                    [](const core::BuildStep &step) { return !step.resume_unit.empty(); });
    bool use_overlay = opts_.tracking_method != TrackingMethod::Snapshot &&
                       executor_.overlay_tracking_available(overlay_submounts_);
    if (use_overlay && resuming_inside_package && !staging.has_layers())
    {
        // Earlier steps wrote straight into the rootfs; stay consistent.
        std::cout << "[TRACK] " << node.node_id << " resumes a snapshot-tracked install\n";
        use_overlay = false;
    }
    if (use_overlay)
    {
        if (resuming_inside_package)
        {
            staging.ensure_layers();
        }
        else
        {
            staging.reset_layers();
        }
        jail_.set_overlay_mounts(staging.mounts());
        run.overlay_staging.emplace(std::move(staging));
        return;
    }
    // Captured writes of an overlay attempt cannot be continued without
    // overlays: start the package over.
    if (staging.has_layers() && resuming_inside_package)
    {
        std::cout << "[TRACK] " << node.node_id
                  << " restarts: its earlier steps were captured in an overlay\n";
        run.first_invalid_step = 0;
    }
    staging.discard();
    run.before_snapshot =
        take_rootfs_snapshot(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
}

/// @brief Extracts (or reuses) the source tree, sets the environment, and stages the kernel config.
/// @param run Node state; receives the source tree and environment.
/// @throws std::runtime_error If extraction or kernel config staging fails.
void Executor::PlanRun::prepare_source_tree(NodeRun &run) const
{
    const core::PackageNode &node = run.node;
    if (run.primary_archive)
    {
        const std::filesystem::path previous_tree =
            opts_.sources_dir / archive_stem(run.primary_archive->filename);
        if (run.has_resume_units && run.first_invalid_step > 0 &&
            std::filesystem::is_directory(previous_tree))
        {
            run.extracted_source_dir = previous_tree;
        }
        else
        {
            run.extracted_source_dir =
                extract_fresh_source_tree(opts_.sources_dir, *run.primary_archive);
        }
    }

    run.env = run.effective().env_overrides;
    run.env["MAKEFLAGS"] = "-j" + std::to_string(opts_.jobs);
    if (is_chroot_context(node.context))
    {
        run.env["LFS"] = "/";
    }

    if (!run.kernel_node || !configured_kernel_)
    {
        return;
    }
    if (!run.extracted_source_dir)
    {
        throw std::runtime_error("Kernel configuration requires an extracted kernel source tree.");
    }
    std::error_code copy_error;
    std::filesystem::copy_file(*configured_kernel_,
                               *run.extracted_source_dir / ".alfs-kernel-config",
                               std::filesystem::copy_options::overwrite_existing, copy_error);
    if (copy_error)
    {
        throw std::runtime_error("Unable to stage the configured kernel .config: " +
                                 copy_error.message());
    }
}

/// @brief Joins a step's commands into one script.
///
/// @details Kernel nodes get their configuration command (`make defconfig`,
/// or the staged `.config` plus `make olddefconfig`) once: after
/// `make mrproper`, or before the first other `make`. Chroot scripts source
/// `/etc/profile.d` first.
///
/// @param run Node state; tracks whether the kernel was configured.
/// @param step Build step.
/// @return Script to run, or an empty string when the step has no commands.
/// @throws std::runtime_error If the kernel tree is missing or a download cannot be staged.
std::string Executor::PlanRun::compose_step_script(NodeRun &run, const core::BuildStep &step) const
{
    const core::PackageNode &node = run.node;
    const auto append_kernel_configuration = [&](std::string &script)
    {
        if (!run.kernel_node || run.kernel_configuration_applied)
        {
            return;
        }
        if (!run.extracted_source_dir)
        {
            throw std::runtime_error(
                "Kernel configuration requires an extracted kernel source tree.");
        }
        run.kernel_configuration_applied = true;
        append_script(script, configured_kernel_
                                  ? "cp .alfs-kernel-config .config && make olddefconfig"
                                  : "make defconfig");
    };

    std::string script;
    for (const std::string &original_command : step.commands)
    {
        const std::string command = effective_command(step, node, original_command);
        const bool make_command = run.kernel_node && is_make_command(command);
        const bool mrproper_command = make_command && command.find("mrproper") != std::string::npos;
        if (make_command && !mrproper_command)
        {
            append_kernel_configuration(script);
        }
        append_script(script, command);
        if (mrproper_command)
        {
            append_kernel_configuration(script);
        }
    }
    if (!script.empty() && is_chroot_context(node.context))
    {
        script = std::string(kChrootProfileSource) + "\n" + script;
    }
    return script;
}

/// @brief Runs a node without resume units as one shell session.
///
/// @details One session runs every step in order, so exports and the
/// working directory carry over between steps.
///
/// @param run Prepared node state.
/// @return False when the session fails.
/// @throws std::runtime_error If the sandbox cannot be started.
bool Executor::PlanRun::run_package_session(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    std::string package_script;
    for (const core::BuildStep &step : node.steps)
    {
        if (step.role == core::CommandRole::Test && !run.run_tests)
        {
            continue;
        }
        std::string step_script = compose_step_script(run, step);
        if (step_script.empty())
        {
            continue;
        }
        if (step.allow_failure)
        {
            step_script = allow_failure_session_script(step_script);
        }
        append_script(package_script, step_script);
    }
    if (package_script.empty())
    {
        return true;
    }
    if (run.extracted_source_dir)
    {
        package_script = command_in_source_tree(package_script, *run.extracted_source_dir,
                                                opts_.sources_dir, node.context);
    }
    const int rc = jail_.run_in_context(node.context, package_script, run.env, run.workdir,
                                        run.env_preamble, run.package_log_path, opts_.verbose);
    if (rc == 0)
    {
        return true;
    }
    std::cerr << "[ERROR] Package " << node.node_id << " failed with exit code " << rc << "\n";
    print_package_log_tail(run.package_log_path);
    run.state["status"] = "failed";
    record_package_metrics(run);
    persist_node_state(run);
    return false;
}

/// @brief Runs a node step by step, checkpointing each resume unit.
///
/// @param run Prepared node state.
/// @param persist_environment Whether exports carry over between steps
///        through the saved environment file.
/// @return False when a step that may not fail fails.
/// @throws std::runtime_error If the sandbox or checkpoint fails.
bool Executor::PlanRun::run_resume_units(NodeRun &run, bool persist_environment)
{
    const core::PackageNode &node = run.node;
    const std::filesystem::path env_state_host_path =
        opts_.sources_dir / (".alfs-env-" + sanitize_package_id(node.node_id) + ".sh");
    const std::string env_state_sandbox_path =
        node.context == core::ExecContext::HostCrossUser
            ? env_state_host_path.string()
            : ("/sources/" + env_state_host_path.filename().string());
    const std::string env_state_source =
        "_alfs_env_state=" + shell_quote(env_state_sandbox_path) + "\n" +
        "if [ -r \"$_alfs_env_state\" ]; then . \"$_alfs_env_state\"; fi\n";

    for (std::size_t step_index = 0; step_index < node.steps.size(); ++step_index)
    {
        const core::BuildStep &step = node.steps[step_index];
        if (!step.resume_unit.empty() && step_index < run.first_invalid_step)
        {
            std::cout << "[SKIP]  " << node.node_id << "/" << step.resume_unit
                      << " already completed\n";
            continue;
        }
        if (step.role == core::CommandRole::Test && !run.run_tests)
        {
            // Record a skipped test unit as done; otherwise every --resume
            // would restart the group from this unit. A later run with tests
            // enabled re-runs it anyway.
            if (!step.resume_unit.empty())
            {
                run.state["units"][step.resume_unit] = {
                    {"status", "completed"},
                    {"node_hash", run.effective().compute_step_hash(step, run.inherited_env)}};
                persist_node_state(run);
            }
            continue;
        }

        std::string step_script = compose_step_script(run, step);
        if (!step_script.empty())
        {
            if (persist_environment)
            {
                step_script = persist_step_environment(step_script, env_state_source);
            }
            if (step.allow_failure)
            {
                step_script = allow_failure_script(step_script);
            }
            if (run.extracted_source_dir)
            {
                step_script = command_in_source_tree(step_script, *run.extracted_source_dir,
                                                     opts_.sources_dir, node.context);
            }
            const int rc =
                jail_.run_in_context(node.context, step_script, run.env, run.workdir,
                                     run.env_preamble, run.package_log_path, opts_.verbose);
            if (rc != 0 && !step.allow_failure)
            {
                std::cerr << "[ERROR] Package " << node.node_id
                          << (step.resume_unit.empty() ? "" : " unit " + step.resume_unit)
                          << " failed with exit code " << rc << "\n";
                print_package_log_tail(run.package_log_path);
                run.state["status"] = "failed";
                record_package_metrics(run);
                if (!step.resume_unit.empty())
                {
                    persist_unit(run, step, "failed");
                }
                else
                {
                    persist_node_state(run);
                }
                return false;
            }
        }
        if (!step.resume_unit.empty())
        {
            persist_unit(run, step, "completed");
            std::cout << "[OK]    " << node.node_id << "/" << step.resume_unit << " completed\n";
        }
    }
    return true;
}

/// @brief Records a resume unit's status (and a group member's) and saves the checkpoint.
/// @param run Node state.
/// @param step Step with a resume unit.
/// @param status `completed` or `failed`.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::persist_unit(NodeRun &run, const core::BuildStep &step,
                                     const std::string &status)
{
    const nlohmann::json unit = {
        {"status", status},
        {"node_hash", run.effective().compute_step_hash(step, run.inherited_env)}};
    run.state["units"][step.resume_unit] = unit;
    if (step.resume_unit.starts_with("package:"))
    {
        run.state["subpackages"][step.resume_unit] = unit;
    }
    persist_node_state(run);
}

/// @brief Merges captured overlay writes, cleans up `.la` files, and computes the manifest.
/// @param run Node state with the active tracking method.
/// @return Manifest of the installed files, or none when tracking is off.
/// @throws std::runtime_error If merging or scanning the rootfs fails.
std::optional<PackageManifest> Executor::PlanRun::finish_file_tracking(NodeRun &run)
{
    const core::PackageNode &node = run.node;
    std::vector<MergedEntry> merged_entries;
    if (run.overlay_staging)
    {
        // Move the captured writes into the rootfs; exactly these paths
        // belong to the package.
        jail_.set_overlay_mounts({});
        merged_entries = run.overlay_staging->merge();
        if (run.overlay_staging->removed_count() > 0)
        {
            std::cout << "[MERGE] " << node.node_id << " removed "
                      << run.overlay_staging->removed_count() << " existing entries\n";
        }
    }
    if (opts_.del_la_files && is_chroot_context(node.context))
    {
        (void)remove_obsolete_libtool_archives(opts_.rootfs_dir);
    }
    const std::filesystem::path ownership_log = opts_.target_mode == TargetMode::Live
                                                    ? std::filesystem::path{}
                                                    : opts_.log_dir / "ownership-map.tsv";
    if (run.overlay_staging)
    {
        std::vector<std::pair<std::string, bool>> paths;
        paths.reserve(merged_entries.size());
        for (const MergedEntry &entry : merged_entries)
        {
            paths.emplace_back(entry.path, entry.preexisting);
        }
        return compute_manifest_for_paths(
            node.node_id, run.node_hash, opts_.rootfs_dir, paths, ownership_log,
            {"/proc", "/sys", "/dev", "/run", "/tmp", "/sources", "/var/lib/alfs"});
    }
    if (run.before_snapshot)
    {
        const RootfsSnapshot after_snapshot =
            take_rootfs_snapshot(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
        return compute_package_manifest(node.node_id, run.node_hash, opts_.rootfs_dir,
                                        *run.before_snapshot, after_snapshot, ownership_log);
    }
    return std::nullopt;
}

/// @brief Saves a package manifest and exports the binary package when enabled.
///
/// @param run Node state.
/// @param manifest Manifest of the installed files.
/// @param previous_manifest_path Earlier (possibly legacy) manifest location, removed when moved.
/// @throws std::runtime_error If the manifest or package cannot be written.
void Executor::PlanRun::store_manifest(const NodeRun &run, const PackageManifest &manifest,
                                       const std::filesystem::path &previous_manifest_path) const
{
    warn_file_conflicts(run.node.node_id, manifest, opts_.rootfs_dir, opts_.log_dir);
    // Manifests live in the target (<rootfs>/var/lib/alfs/manifests).
    const std::filesystem::path manifest_path =
        package_manifest_path(opts_.rootfs_dir, run.node.node_id);
    save_package_manifest(manifest, manifest_path);
    if (previous_manifest_path != manifest_path && !previous_manifest_path.empty())
    {
        std::error_code legacy_error;
        std::filesystem::remove(previous_manifest_path, legacy_error);
    }
    if (opts_.package_format == PackageFormat::None || manifest.files.empty())
    {
        return;
    }
    PackageExportOptions export_options;
    export_options.format = opts_.package_format;
    export_options.output_dir = opts_.package_dir;
    export_options.target_arch = plan_.target_arch;
    export_options.distro_name = plan_.distro_name;
    const std::filesystem::path package_path =
        export_binary_package(run.node, manifest, opts_.rootfs_dir, export_options);
    std::cout << "[PKG]   Exported " << package_path.filename().string() << '\n';
}

/// @brief Records package duration and signed rootfs disk change in the node state.
/// @param run Node state with the start time and initial disk usage.
/// @return Elapsed package duration in whole seconds.
/// @throws std::runtime_error If rootfs traversal fails.
std::int64_t Executor::PlanRun::record_package_metrics(NodeRun &run) const
{
    const auto elapsed_seconds = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - run.start)
                                     .count();
    const std::uintmax_t rootfs_bytes_after =
        rootfs_used_bytes(opts_.rootfs_dir, opts_.sources_dir, snapshot_scope_);
    const double disk_delta_mb = (static_cast<long double>(rootfs_bytes_after) -
                                  static_cast<long double>(run.rootfs_bytes_before)) /
                                 (1024.0L * 1024.0L);
    run.state["elapsed_seconds"] = static_cast<std::int64_t>(elapsed_seconds);
    run.state["disk_delta_mb"] = disk_delta_mb;
    return static_cast<std::int64_t>(elapsed_seconds);
}

/// @brief Stores the node's checkpoint entry and saves the checkpoint.
/// @param run Node state.
/// @throws std::runtime_error If the checkpoint cannot be written.
void Executor::PlanRun::persist_node_state(const NodeRun &run)
{
    progress_.packages[run.node_id] = run.state;
    save_progress();
}

/// @brief Strips debug symbols when requested and exports the final rootfs archive.
/// @return False when stripping fails.
/// @throws std::runtime_error If the archive cannot be written.
bool Executor::PlanRun::finish()
{
    if (opts_.strip_binaries)
    {
        if (opts_.dry_run)
        {
            std::cout << "[DRY-RUN STRIP] Stripping debug symbols in ChrootRoot\n";
        }
        else
        {
            std::cout << "[STRIP] Stripping debug symbols from libraries and binaries...\n";
            const int strip_result = jail_.run_in_context(core::ExecContext::ChrootRoot,
                                                          make_debug_symbol_strip_script(), {},
                                                          std::filesystem::path("/"));
            if (strip_result != 0)
            {
                std::cerr << "[ERROR] Debug-symbol stripping failed with exit code " << strip_result
                          << "\n";
                return false;
            }
        }
    }
    if (!opts_.dry_run && !opts_.no_export)
    {
        export_rootfs(plan_, opts_.rootfs_dir, opts_.output_file,
                      opts_.log_dir / "ownership-map.tsv");
    }
    return true;
}

/// @brief Checks a plan against the options and the target before anything runs.
///
/// @details Live mode also turns off exporting, the temporary snapshot, and
/// stripping, which make no sense on the running system.
///
/// @param plan Build plan to check.
/// @throws std::runtime_error If the plan cannot run with these options.
void Executor::validate_plan(const core::BuildPlan &plan)
{
    if (!opts_.break_at.empty() &&
        std::find(plan.execution_order.begin(), plan.execution_order.end(), opts_.break_at) ==
            plan.execution_order.end())
    {
        throw std::runtime_error("Breakpoint node '" + opts_.break_at +
                                 "' was not found in the build plan.");
    }
    if (opts_.target_mode == TargetMode::Staged && is_host_root_directory(opts_.rootfs_dir))
    {
        throw std::runtime_error(
            "Refusing to use the running system's / as a staged target; use live mode.");
    }
    if (opts_.target_mode == TargetMode::Live)
    {
        validate_live_plan(plan);
    }
    if (opts_.package_format != PackageFormat::None && !opts_.track_files)
    {
        throw std::runtime_error("Binary package export requires track_files to be enabled.");
    }
    if (!core::is_supported_profile(plan.profile))
    {
        throw std::runtime_error("Build plan contains unsupported profile '" + plan.profile + "'.");
    }
    const std::string expected_host_book =
        core::profile_uses_mlfs_base(plan.profile) ? "mlfs" : "lfs";
    if (plan.host_requirements_book != expected_host_book || plan.host_requirements_script.empty())
    {
        throw std::runtime_error("Build plan is missing the profile-matched host requirements "
                                 "script; regenerate the plan.");
    }
}

/// @brief Checks that a live-mode plan only installs add-on packages into `/`.
/// @param plan Build plan to check.
/// @throws std::runtime_error If the plan needs a staged target.
void Executor::validate_live_plan(const core::BuildPlan &plan)
{
    if (!is_host_root_directory(opts_.rootfs_dir))
    {
        throw std::runtime_error("Live mode only works on the running system (/).");
    }
    if (!opts_.skip_setup)
    {
        throw std::runtime_error(
            "Live mode installs add-on packages only; the base setup cannot run on /.");
    }
    if (std::any_of(plan.execution_order.begin(), plan.execution_order.end(),
                    [&](const std::string &node_id)
                    {
                        const auto node = plan.nodes.find(node_id);
                        return node != plan.nodes.end() &&
                               node->second.context == core::ExecContext::HostCrossUser;
                    }))
    {
        throw std::runtime_error("Live mode cannot run cross-toolchain (host) packages.");
    }
    // A live system is not archived, and stripping every binary of the
    // running system in place is not something to do implicitly.
    opts_.no_export = true;
    opts_.save_temp_system = false;
    if (opts_.strip_binaries)
    {
        std::cerr << "[WARN] --strip is ignored in live mode.\n";
        opts_.strip_binaries = false;
    }
}

/// @brief Executes a validated plan, preparing sources per package, and exporting rootfs.
///
/// @param plan Build plan to execute.
/// @return True when all required commands and artifact export succeed.
/// @throws std::runtime_error If plan validation or a required filesystem operation fails.
bool Executor::execute_plan(const core::BuildPlan &plan)
{
    validate_plan(plan);
    PlanRun run(*this, plan);
    return run.execute();
}
} // namespace alfs::runner
