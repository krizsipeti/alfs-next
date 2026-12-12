#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
    /// @brief Metadata for a single file, directory, or symlink installed by a package.
    struct TrackedFile
    {
        std::string path;
        std::string type;
        std::uint64_t size = 0;
        std::uint32_t mode = 0;
        std::uint64_t uid = 0;
        std::uint64_t gid = 0;
        std::string sha256;
        std::string symlink_target;
        /// @brief True when the path already existed (with the same type) before
        ///        the package was installed, i.e. the package only modified it.
        ///        Such entries (for example /etc/shells or /usr/share/info/dir)
        ///        are never deleted on uninstall because other software owns them.
        bool preexisting = false;
    };
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
        TrackedFile,
        path,
        type,
        size,
        mode,
        uid,
        gid,
        sha256,
        symlink_target,
        preexisting)

    /// @brief Manifest of all files added or modified by a package build.
    struct PackageManifest
    {
        std::string node_id;
        std::string node_hash;
        std::vector<TrackedFile> files;
    };

    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(
        PackageManifest,
        node_id,
        node_hash,
        files)

    /// @brief Lightweight filesystem entry recorded during a rootfs snapshot.
    struct SnapshotEntry
    {
        std::string type;
        std::uint64_t size = 0;
        std::int64_t mtime_ns = 0;
        std::uint32_t mode = 0;
        std::string symlink_target;
    };

    /// @brief Map from normalized in-chroot path to its snapshot metadata.
    using RootfsSnapshot = std::map<std::string, SnapshotEntry>;

    /// @brief Traverses rootfs without following symlinks and records entry metadata.
    ///
    /// Excludes `sources` and `rootfs / "tmp"` (and everything under them).
    ///
    /// @param rootfs Path to the target rootfs directory.
    /// @param sources Path to the sources directory to exclude.
    /// @return A map of normalized in-chroot paths to snapshot entries.
    /// @throws None.
    [[nodiscard]] RootfsSnapshot take_rootfs_snapshot(
        const std::filesystem::path &rootfs,
        const std::filesystem::path &sources);

    /// @brief Computes the lowercase hexadecimal SHA-256 digest of a file.
    ///
    /// @param file_path Path to the file whose bytes should be hashed.
    /// @return Lowercase hexadecimal SHA-256 digest.
    /// @throws std::runtime_error If the file cannot be opened or read, or hashing fails.
    [[nodiscard]] std::string compute_file_sha256(
        const std::filesystem::path &file_path);

    /// @brief Copies a host-unreadable regular file into a staging destination.
    ///
    /// Temporarily grants owner-read permission to the source and restores its complete original mode.
    ///
    /// @param source Source file opened without following its final symlink.
    /// @param destination Destination file created or truncated with owner-only access.
    /// @return True when the complete file was copied; false when reading or writing fails.
    /// @throws None.
    [[nodiscard]] bool copy_unreadable_file(
        const std::filesystem::path &source,
        const std::filesystem::path &destination);

    /// @brief Computes a PackageManifest by diffing two rootfs snapshots.
    ///
    /// @param node_id Package node identifier.
    /// @param node_hash Package node hash.
    /// @param rootfs Path to the target rootfs directory.
    /// @param before Snapshot taken before the package build.
    /// @param after Snapshot taken after the package build.
    /// @param ownership_log Path to ownership-map.tsv (optional; may not exist).
    /// @return Manifest containing added or modified entries sorted by path.
    /// @throws std::runtime_error If hashing a regular file fails.
    [[nodiscard]] PackageManifest compute_package_manifest(
        std::string_view node_id,
        std::string_view node_hash,
        const std::filesystem::path &rootfs,
        const RootfsSnapshot &before,
        const RootfsSnapshot &after,
        const std::filesystem::path &ownership_log);

    /// @brief Atomically writes a PackageManifest as formatted JSON.
    ///
    /// @param manifest Manifest to serialize.
    /// @param manifest_path Destination file path.
    /// @throws std::runtime_error If creating directories or writing fails.
    void save_package_manifest(
        const PackageManifest &manifest,
        const std::filesystem::path &manifest_path);

    /// @brief Loads a PackageManifest from a JSON file.
    ///
    /// @param manifest_path Path to the manifest JSON file.
    /// @return Deserialized PackageManifest.
    /// @throws std::runtime_error If opening or parsing the file fails.
    [[nodiscard]] PackageManifest load_package_manifest(
        const std::filesystem::path &manifest_path);

    /// @brief Removes files and symlinks recorded in a manifest from rootfs, followed by empty directories.
    ///
    /// Directories are only removed if they become empty and are not shared with other installed files.
    /// Regular files and symlinks are removed in reverse lexicographical path order.
    /// Paths under `/sources` or `/tmp` or escaping `rootfs` are never touched.
    /// Entries marked `preexisting` (files the package merely modified) are kept,
    /// as are regular files whose current SHA-256 no longer matches the manifest
    /// (edited by the user or replaced by another package) and entries whose
    /// on-disk type changed.
    ///
    /// @param manifest Previously recorded manifest for the package being replaced.
    /// @param rootfs Target root filesystem directory.
    /// @param protected_paths Set of normalized in-chroot paths still owned by other packages (must not be deleted).
    /// @return Number of filesystem entries removed.
    /// @throws std::runtime_error If a path escapes rootfs or an unrecoverable filesystem error occurs.
    [[nodiscard]] std::size_t uninstall_package_manifest(
        const PackageManifest &manifest,
        const std::filesystem::path &rootfs,
        const std::set<std::string> &protected_paths = {});
} // namespace alfs::runner
