#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "ExecutorDetail.hpp"
#include "PackageManifestDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
/// @brief Maps a node ID to a file-name-safe manifest stem.
/// @param node_id Package node identifier.
/// @return ID with every character other than [A-Za-z0-9_-] replaced by '-'.
/// @throws None.
std::string manifest_stem(std::string_view node_id)
{
    std::string result;
    result.reserve(node_id.size());
    for (const unsigned char character : node_id)
        result.push_back(std::isalnum(character) != 0 || character == '-' || character == '_'
                             ? static_cast<char>(character)
                             : '-');
    return result.empty() ? "package" : result;
}

/// @brief Lists the `.json` files of a directory, sorted.
/// @param directory Directory to scan (may be missing).
/// @return Sorted manifest file paths.
/// @throws None.
std::vector<std::filesystem::path> manifest_files_in(const std::filesystem::path &directory)
{
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    if (directory.empty() || !std::filesystem::is_directory(directory, ec))
        return files;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec))
    {
        std::error_code type_error;
        if (entry.is_regular_file(type_error) && entry.path().extension() == ".json")
            files.push_back(entry.path());
    }
    std::ranges::sort(files);
    return files;
}

} // namespace

std::filesystem::path manifest_store_directory(const std::filesystem::path &rootfs)
{
    return rootfs / "var" / "lib" / "alfs" / "manifests";
}

std::filesystem::path package_manifest_path(const std::filesystem::path &rootfs,
                                            std::string_view node_id)
{
    return manifest_store_directory(rootfs) / (manifest_stem(node_id) + ".json");
}

std::filesystem::path legacy_package_manifest_path(const std::filesystem::path &log_dir,
                                                   std::string_view node_id)
{
    return log_dir / "manifests" / (manifest_stem(node_id) + ".json");
}

std::filesystem::path find_package_manifest(const std::filesystem::path &rootfs,
                                            const std::filesystem::path &log_dir,
                                            std::string_view node_id)
{
    std::error_code ec;
    std::filesystem::path stored = package_manifest_path(rootfs, node_id);
    if (std::filesystem::is_regular_file(stored, ec))
        return stored;
    if (!log_dir.empty())
    {
        const std::filesystem::path legacy = legacy_package_manifest_path(log_dir, node_id);
        if (std::filesystem::is_regular_file(legacy, ec))
            return legacy;
    }
    return {};
}

std::map<std::string, std::pair<std::filesystem::path, PackageManifest>>
load_package_manifests(const std::filesystem::path &rootfs, const std::filesystem::path &log_dir)
{
    std::map<std::string, std::pair<std::filesystem::path, PackageManifest>> manifests;
    for (const std::filesystem::path &directory :
         {manifest_store_directory(rootfs),
          log_dir.empty() ? std::filesystem::path{} : log_dir / "manifests"})
    {
        for (const std::filesystem::path &file : manifest_files_in(directory))
        {
            // NOLINTNEXTLINE(misc-const-correctness): moved into the map below.
            PackageManifest manifest = load_package_manifest(file);
            const std::string node_id = manifest.node_id;
            manifests.try_emplace(node_id, file, std::move(manifest));
        }
    }
    return manifests;
}

std::size_t refresh_manifest_file_digests(const std::filesystem::path &rootfs,
                                          const std::filesystem::path &log_dir,
                                          const std::set<std::string> &changed_paths)
{
    if (changed_paths.empty())
        return 0;
    std::size_t updated = 0;
    for (auto &[node_id, stored] : load_package_manifests(rootfs, log_dir))
    {
        auto &[manifest_path, manifest] = stored;
        bool changed = false;
        for (TrackedFile &entry : manifest.files)
        {
            if (entry.type != "file" || !changed_paths.contains(entry.path))
                continue;
            const std::filesystem::path host_path =
                rootfs / std::filesystem::path(entry.path).relative_path();
            struct stat file_info{};
            if (::lstat(host_path.c_str(), &file_info) != 0 || !S_ISREG(file_info.st_mode))
                continue;
            std::string digest;
            try
            {
                digest = compute_file_sha256(host_path);
            }
            catch (const std::exception &error)
            {
                std::cerr << "[WARN] Unable to refresh the SHA-256 of " << entry.path
                          << " in the manifest of " << node_id << ": " << error.what() << '\n';
                continue;
            }
            const auto size = static_cast<std::uint64_t>(file_info.st_size);
            if (digest == entry.sha256 && size == entry.size)
                continue;
            entry.sha256 = std::move(digest);
            entry.size = size;
            changed = true;
            ++updated;
        }
        if (changed)
            save_package_manifest(
                manifest, manifest_path,
                core::is_same_or_below(manifest_path, rootfs) ? rootfs : std::filesystem::path{});
    }
    return updated;
}

std::size_t migrate_legacy_manifests(const std::filesystem::path &rootfs,
                                     const std::filesystem::path &log_dir)
{
    if (log_dir.empty())
        return 0;
    std::size_t moved = 0;
    for (const std::filesystem::path &legacy : manifest_files_in(log_dir / "manifests"))
    {
        const PackageManifest manifest = load_package_manifest(legacy);
        const std::filesystem::path stored = package_manifest_path(rootfs, manifest.node_id);
        std::error_code ec;
        if (!std::filesystem::exists(stored, ec))
        {
            save_package_manifest(manifest, stored, rootfs);
            ++moved;
        }
        std::filesystem::remove(legacy, ec);
        if (ec)
            throw std::runtime_error("Unable to delete migrated manifest " + legacy.string() +
                                     ": " + ec.message());
    }
    return moved;
}

} // namespace alfs::runner
