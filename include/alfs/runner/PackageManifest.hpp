#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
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

/// @brief Serializes a manifest entry.
/// @details A path or link target that is not UTF-8 (a file name in another encoding) is kept
/// exactly through core::set_json_bytes() (`path_hex`, `symlink_target_hex`), so it never stops
/// a manifest from being written; valid UTF-8 is written as before.
/// @param json Set to the entry's JSON object.
/// @param file Entry to serialize.
/// @throws std::bad_alloc If memory runs out.
void to_json(nlohmann::json &json, const TrackedFile &file);

/// @brief Reads a manifest entry; a missing member keeps its default.
/// @details Restores the exact bytes of a path or link target that to_json() stored as hex.
/// @param json Entry's JSON object.
/// @param file Set to the entry.
/// @throws nlohmann::json::exception If @p json is not an object or a member has the wrong type.
void from_json(const nlohmann::json &json, TrackedFile &file);

/// @brief Manifest of all files added or modified by a package build.
struct PackageManifest
{
    std::string node_id;
    std::string node_hash;
    std::vector<TrackedFile> files;
};

// NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PackageManifest, node_id, node_hash, files)

/// @brief Lightweight filesystem entry recorded during a rootfs snapshot.
struct SnapshotEntry
{
    std::string type;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    /// @brief Inode change time; unlike mtime it cannot be preserved, so a
    ///        file reinstalled with `install -p` or `cp -a` still shows up.
    std::int64_t ctime_ns = 0;
    std::uint32_t mode = 0;
    std::string symlink_target;
};

/// @brief Map from normalized in-chroot path to its snapshot metadata.
using RootfsSnapshot = std::map<std::string, SnapshotEntry>;

/// @brief Which parts of a root filesystem file tracking looks at.
///
/// @details Paths are in-root, absolute (`/var/log`). A `skipped` directory
/// is recorded itself but never descended into; below a
/// `directories_only` directory only subdirectories are recorded, so a
/// package's `install -d /var/log/foo` is tracked while log, cache, or
/// spool files written by the running system are not.
struct SnapshotScope
{
    std::vector<std::string> skipped;
    std::vector<std::string> directories_only;
};

/// @brief Returns the file-tracking scope for a staged tree or a live system.
///
/// @details Both skip pseudo and scratch filesystems (/proc, /sys, /dev,
/// /run, /tmp) and alfs-next's own state (/var/lib/alfs). A live system
/// additionally skips user data and mount points (/home, /root, /media,
/// /mnt, /lost+found, /var/tmp) and records only directories below
/// /var/log, /var/cache, /var/spool, and /var/mail, because other
/// processes keep writing there while a package builds.
///
/// @param live_system True for the running system.
/// @return Scope for take_rootfs_snapshot() and rootfs_used_bytes().
/// @throws None.
[[nodiscard]] SnapshotScope snapshot_scope_for(bool live_system);

/// @brief Returns the manifest directory kept inside the target system.
///
/// @details Manifests live next to the installed database
/// (`<rootfs>/var/lib/alfs/manifests`), so a system built on a host keeps
/// its package file lists after it is booted.
///
/// @param rootfs Target root filesystem.
/// @return Manifest directory path.
/// @throws None.
[[nodiscard]] std::filesystem::path manifest_store_directory(const std::filesystem::path &rootfs);

/// @brief Returns the store path of one package's manifest.
///
/// @param rootfs Target root filesystem.
/// @param node_id Package node identifier.
/// @return `<store>/<sanitized id>.json`.
/// @throws None.
[[nodiscard]] std::filesystem::path package_manifest_path(const std::filesystem::path &rootfs,
                                                          std::string_view node_id);

/// @brief Returns where releases before the in-target store kept a manifest.
///
/// @param log_dir Build logs directory.
/// @param node_id Package node identifier.
/// @return `<log_dir>/manifests/<sanitized id>.json`.
/// @throws None.
[[nodiscard]] std::filesystem::path
legacy_package_manifest_path(const std::filesystem::path &log_dir, std::string_view node_id);

/// @brief Finds a package manifest in the store, then in the legacy log location.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory (may be empty).
/// @param node_id Package node identifier.
/// @return Existing manifest path, or an empty path.
/// @throws None.
[[nodiscard]] std::filesystem::path find_package_manifest(const std::filesystem::path &rootfs,
                                                          const std::filesystem::path &log_dir,
                                                          std::string_view node_id);

/// @brief Loads every manifest of a target (store first, legacy logs second).
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory (may be empty).
/// @return Manifest file paths and contents keyed by node ID, sorted.
/// @throws std::runtime_error If a manifest file cannot be parsed.
[[nodiscard]] std::map<std::string, std::pair<std::filesystem::path, PackageManifest>>
load_package_manifests(const std::filesystem::path &rootfs, const std::filesystem::path &log_dir);

/// @brief Moves manifests from `<log_dir>/manifests` into the target store.
///
/// @details A store manifest always wins; a legacy copy of the same
/// package is then just deleted. Called before anything changes a target.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory.
/// @return Number of manifests moved into the store.
/// @throws std::runtime_error If a manifest cannot be copied or deleted.
std::size_t migrate_legacy_manifests(const std::filesystem::path &rootfs,
                                     const std::filesystem::path &log_dir);

/// @brief Traverses rootfs without following symlinks and records entry metadata.
///
/// Excludes `sources` and `rootfs / "tmp"` (and everything under them), and
/// applies @p scope (see SnapshotScope). Entries that vanish or cannot be
/// inspected during the walk are ignored.
///
/// @param rootfs Path to the target rootfs directory.
/// @param sources Path to the sources directory to exclude.
/// @param scope Paths to skip or to record as directories only.
/// @return A map of normalized in-chroot paths to snapshot entries.
/// @throws None.
[[nodiscard]] RootfsSnapshot
take_rootfs_snapshot(const std::filesystem::path &rootfs, const std::filesystem::path &sources,
                     const SnapshotScope &scope = snapshot_scope_for(false));

/// @brief Sums the sizes of regular files in a rootfs, honoring a scope.
///
/// @param rootfs Target rootfs directory.
/// @param sources Sources directory to exclude.
/// @param scope Paths to skip (directories-only trees count no files).
/// @return Total bytes of regular files.
/// @throws None; unreadable or vanished entries are skipped.
[[nodiscard]] std::uintmax_t rootfs_used_bytes(const std::filesystem::path &rootfs,
                                               const std::filesystem::path &sources,
                                               const SnapshotScope &scope);

/// @brief Computes the lowercase hexadecimal SHA-256 digest of a file.
///
/// @param file_path Path to the file whose bytes should be hashed.
/// @return Lowercase hexadecimal SHA-256 digest.
/// @throws std::runtime_error If the file cannot be opened or read, or hashing fails.
[[nodiscard]] std::string compute_file_sha256(const std::filesystem::path &file_path);

/// @brief Copies a host-unreadable regular file into a staging destination.
///
/// Temporarily grants owner-read permission to the source and restores its complete original mode.
///
/// @param source Source file opened without following its final symlink.
/// @param destination Destination file created or truncated with owner-only access.
/// @return True when the complete file was copied; false when reading or writing fails.
/// @throws None.
[[nodiscard]] bool copy_unreadable_file(const std::filesystem::path &source,
                                        const std::filesystem::path &destination);

/// @brief Where a manifest takes the owners of its entries from.
enum class ManifestOwners
{
    /// The owners on disk (live systems, where ownership changes really happen).
    Real,
    /// The owners a rootless build recorded in the rootfs's ownership map
    /// (`var/lib/alfs/ownership-map.tsv`); a path the map does not name belongs to root.
    Recorded,
};

/// @brief Computes a PackageManifest by diffing two rootfs snapshots.
///
/// @param node_id Package node identifier.
/// @param node_hash Package node hash.
/// @param rootfs Path to the target rootfs directory.
/// @param before Snapshot taken before the package build.
/// @param after Snapshot taken after the package build.
/// @param owners Whether the owners come from disk or from the rootfs's ownership map
///        (which may be missing: then every entry belongs to root).
/// @return Manifest containing added or modified entries sorted by path.
/// @throws std::runtime_error If hashing a regular file fails.
[[nodiscard]] PackageManifest
compute_package_manifest(std::string_view node_id, std::string_view node_hash,
                         const std::filesystem::path &rootfs, const RootfsSnapshot &before,
                         const RootfsSnapshot &after, ManifestOwners owners);

/// @brief Builds a manifest from an explicit list of installed paths.
///
/// @details Used by overlay tracking, where the merge knows exactly which
/// paths the package placed. Paths that no longer exist (removed by later
/// post-processing) and paths at or below an @p excluded prefix are
/// skipped; metadata, owners, and digests are read from the rootfs.
///
/// @param node_id Package node identifier.
/// @param node_hash Content hash for the package node.
/// @param rootfs Root filesystem containing the files.
/// @param paths In-root paths with their "already existed" flag.
/// @param owners Whether the owners come from disk or from the rootfs's ownership map.
/// @param excluded In-root prefixes never recorded.
/// @return Manifest sorted by path.
/// @throws std::runtime_error If a readable file cannot be hashed.
[[nodiscard]] PackageManifest
compute_manifest_for_paths(std::string_view node_id, std::string_view node_hash,
                           const std::filesystem::path &rootfs,
                           const std::vector<std::pair<std::string, bool>> &paths,
                           ManifestOwners owners, const std::vector<std::string> &excluded);

/// @brief Whether an in-root path is a build tool's cache in root's home.
///
/// `/root/.cargo` (crates `cargo` downloads), `/root/.cache` (g-ir-scanner,
/// pip, Go), `/root/.npm`, and `/root/go` are written as a side effect of
/// building, are shared by every package that uses the tool, and belong to
/// none of them: manifests never record them, and a loaded manifest drops
/// them, so `remove` never deletes a shared cache and conflicts are not
/// reported for it. Root's own startup files (`/root/.bashrc`) stay tracked.
///
/// @param in_root_path Absolute in-root path such as `/root/.cargo/registry`.
/// @return True for the cache directories and everything below them.
/// @throws None.
[[nodiscard]] bool is_build_cache_path(std::string_view in_root_path) noexcept;

/// @brief Atomically writes a PackageManifest as formatted JSON.
///
/// @details Durable and symlink-safe (core::write_file_atomically()).
///
/// @param manifest Manifest to serialize.
/// @param manifest_path Destination file path.
/// @param rootfs When the manifest lives in a target, that target's root: the
///     path is then resolved inside it, so a link planted by a build command
///     cannot redirect the write. Empty for a manifest outside any target.
/// @throws std::runtime_error If creating directories or writing fails.
void save_package_manifest(const PackageManifest &manifest,
                           const std::filesystem::path &manifest_path,
                           const std::filesystem::path &rootfs = {});

/// @brief Loads a PackageManifest from a JSON file.
///
/// @param manifest_path Path to the manifest JSON file.
/// @return Deserialized PackageManifest.
/// @throws std::runtime_error If opening or parsing the file fails.
[[nodiscard]] PackageManifest load_package_manifest(const std::filesystem::path &manifest_path);

/// @brief Re-records size and SHA-256 of files changed after their manifests were written.
///
/// @details Used after the final debug-symbol strip pass, which rewrites
/// installed binaries and libraries. Without it, uninstall_package_manifest()
/// would treat every stripped file as modified by someone else and keep it.
/// Only regular-file entries whose path is in @p changed_paths are touched,
/// and only manifests that actually change are rewritten.
///
/// @param rootfs Target root filesystem.
/// @param log_dir Build logs directory, for legacy manifests (may be empty).
/// @param changed_paths Normalized in-chroot paths (`/usr/bin/foo`).
/// @return Number of manifest entries updated.
/// @throws std::runtime_error If a manifest cannot be read or written.
std::size_t refresh_manifest_file_digests(const std::filesystem::path &rootfs,
                                          const std::filesystem::path &log_dir,
                                          const std::set<std::string> &changed_paths);

/// @brief Removes files and symlinks recorded in a manifest from rootfs, followed by empty
/// directories.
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
/// @param protected_paths Set of normalized in-chroot paths still owned by other packages (must not
/// be deleted).
/// @param sync_directories Whether to fsync directories changed by successful unlinks before
/// returning. Package removal uses this while its durable journal is active.
/// @return Number of filesystem entries removed.
/// @throws std::runtime_error If a path escapes rootfs or an unrecoverable filesystem error occurs.
[[nodiscard]] std::size_t
uninstall_package_manifest(const PackageManifest &manifest, const std::filesystem::path &rootfs,
                           const std::set<std::string> &protected_paths = {},
                           bool sync_directories = false);
} // namespace alfs::runner
