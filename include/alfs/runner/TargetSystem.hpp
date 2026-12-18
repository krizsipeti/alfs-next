#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief Kind of root filesystem alfs-next is working on.
///
/// @details The two modes share the dependency resolver and the package
/// pipeline but differ in how the sandbox, ownership, and file tracking
/// work:
/// - Staged: a target tree on the build host (for example /mnt/lfs) that is
///   built rootless; ownership is recorded in a map and applied on export.
/// - Live: the running system itself (`/`), changed in place by the real
///   root user; no export, no rootless ownership shim, and file tracking
///   skips user data and volatile trees.
enum class TargetMode
{
    Staged,
    Live
};

/// @brief Returns the textual mode name ("staged" or "live").
/// @param mode Target mode.
/// @return Stable lower-case name.
/// @throws None.
[[nodiscard]] std::string_view target_mode_name(TargetMode mode);

/// @brief Tells whether a rootfs path names the host's own root directory.
///
/// @param rootfs Candidate root filesystem path (relative paths are resolved).
/// @return True when the canonical path is `/` (also through symlinks).
/// @throws std::filesystem::filesystem_error If canonicalization fails.
[[nodiscard]] bool is_host_root_directory(const std::filesystem::path &rootfs);

/// @brief Validates the combination of the rootfs and the requested mode.
///
/// @param rootfs Root filesystem the command will change.
/// @param live_requested True when the user asked for live mode (`--live`).
/// @return The validated target mode.
/// @throws std::runtime_error When a staged command targets `/`, or a live
///         command targets anything other than `/`.
[[nodiscard]] TargetMode resolve_target_mode(const std::filesystem::path &rootfs,
                                             bool live_requested);

/// @brief Ensures the process can change the running system.
///
/// @param effective_uid Effective user ID to check (normally geteuid()).
/// @throws std::runtime_error Unless @p effective_uid is 0.
void require_live_privileges(unsigned effective_uid);

/// @brief Returns the per-target state directory (`<rootfs>/var/lib/alfs`).
///
/// @param rootfs Target root filesystem.
/// @return Directory holding installed.json, manifests, and the lock file.
/// @throws None.
[[nodiscard]] std::filesystem::path alfs_state_directory(const std::filesystem::path &rootfs);

/// @brief Ensures a target is an existing system before adding packages.
///
/// @details Rejects missing or empty targets, which would otherwise start
/// a fresh bootstrap in the wrong place. A system without an installed
/// database but with /etc/passwd (for example a hand-built LFS) is
/// accepted; the caller may warn about it.
///
/// @param rootfs Target root filesystem.
/// @return True when the target carries an alfs-next installed database.
/// @throws std::runtime_error When the target is not an installed system.
bool require_existing_system(const std::filesystem::path &rootfs);

/// @brief How a TargetLock shares the target.
enum class TargetLockMode
{
    /// @brief build/add/remove: the only process working on the target.
    Exclusive,
    /// @brief deploy/image/pack: readers that may run together, but never during a writer.
    Shared,
};

/// @brief Advisory lock on a target root filesystem.
///
/// @details Serializes build/add/remove runs on the same target so the
/// installed database and manifests are never written concurrently, and keeps
/// readers (deploy, image, pack) from copying a rootfs a build is changing.
/// The lock is released when the object is destroyed (or the process exits).
///
/// The lock is a `flock` on the rootfs directory itself, not on a file inside
/// it: build steps run with the rootfs as their `/` and can write anywhere
/// below it, so a lock file there could be replaced and two runs would no
/// longer exclude each other. The directory they cannot replace. The holder
/// is found through `/proc/locks` (`target_lock_holder`), which the kernel
/// keeps, not through a process ID written into the target.
class TargetLock
{
public:
    /// @brief Acquires the lock without blocking.
    ///
    /// @details A shared lock creates nothing (deploy runs as root and must not
    /// leave a root-owned directory behind): without a rootfs no build has run
    /// there, and nothing is locked.
    ///
    /// @param rootfs Target root filesystem; an exclusive lock creates it when missing.
    /// @param mode Exclusive for writers, Shared for readers.
    /// @throws std::runtime_error When a conflicting process holds the lock or
    ///         the rootfs cannot be created or opened.
    explicit TargetLock(const std::filesystem::path &rootfs,
                        TargetLockMode mode = TargetLockMode::Exclusive);
    ~TargetLock();
    TargetLock(const TargetLock &) = delete;
    TargetLock &operator=(const TargetLock &) = delete;
    TargetLock(TargetLock &&) = delete;
    TargetLock &operator=(TargetLock &&) = delete;

private:
    int descriptor_ = -1;
};
} // namespace alfs::runner
