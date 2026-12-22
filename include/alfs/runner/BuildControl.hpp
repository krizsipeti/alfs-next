#pragma once

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include <sys/types.h>

namespace alfs::runner
{

/// @brief Installs the signal handlers of a `build` run.
///
/// @details The first `SIGINT` asks the run to stop: the running sandbox is
/// ended (by the signal itself when it reaches the whole process group, or
/// by `NamespaceJail` when only alfs-builder got it), the package is
/// recorded as failed in `logs/build-state.json`, and the run ends without
/// starting another package or step, so `build --resume` continues from there. A
/// second `SIGINT` terminates at once. `SIGUSR1` asks the run to stop after
/// the current package (a breakpoint at the next package boundary).
/// @throws std::system_error If a handler cannot be installed.
void install_build_signal_handlers();

/// @brief Asks the run to stop as soon as possible (what `SIGINT` does).
/// @throws None. Async-signal-safe.
void request_build_stop() noexcept;

/// @brief Asks the run to stop after the current package (what `SIGUSR1` does).
/// @throws None. Async-signal-safe.
void request_stop_after_package() noexcept;

/// @brief Tells whether a stop was requested.
/// @return True after `SIGINT` or `request_build_stop`.
/// @throws None.
[[nodiscard]] bool build_stop_requested() noexcept;

/// @brief Tells whether a stop after the current package was requested.
/// @return True after `SIGUSR1` or `request_stop_after_package`.
/// @throws None.
[[nodiscard]] bool stop_after_package_requested() noexcept;

/// @brief Clears both requests (for tests and a new run in the same process).
/// @throws None.
void reset_build_control() noexcept;

/// @brief Finds the process that holds the target lock of a rootfs (see `TargetLock`).
///
/// @details Opens the rootfs directory read-only and tries a shared lock, so
/// nothing is created and a running build is not disturbed. The holder comes
/// from `/proc/locks`, never from a file the build's sandbox could write.
/// @param rootfs Target root filesystem.
/// @return Process ID of the exclusive holder (0 when `/proc/locks` does not
///         name it), or nothing when no writer holds the lock or there is no rootfs.
/// @throws None.
[[nodiscard]] std::optional<pid_t> target_lock_holder(const std::filesystem::path &rootfs);

/// @brief Finds the device of a mount in `/proc/self/mountinfo` text.
///
/// @details `/proc/locks` names a locked file by the device of its file system's superblock,
/// which `stat()` does not report on btrfs: there each subvolume has a device of its own.
/// mountinfo lists the superblock's device (third field, decimal `major:minor`) per mount ID
/// (first field). Used by target_lock_holder(); pure, so tests feed it text.
/// @param mountinfo Text of `/proc/self/mountinfo`.
/// @param mount_id Mount ID, as the `mnt_id:` line of `/proc/self/fdinfo/<fd>` gives it.
/// @return The device, or no value when no well-formed line has that ID.
/// @throws None.
[[nodiscard]] std::optional<dev_t> mount_device(std::string_view mountinfo,
                                                std::string_view mount_id) noexcept;

/// @brief Finds the holder of an exclusive `flock` in `/proc/locks` text.
///
/// @details Lines look like `3: FLOCK  ADVISORY  WRITE 1234 08:02:131 0 EOF` (major and minor
/// device numbers in hex, the inode in decimal); a waiting request has `->` after the number and
/// does not count, nor do POSIX locks and shared ones. Used by target_lock_holder(); pure, so
/// tests feed it text.
/// @param locks Text of `/proc/locks`.
/// @param devices Devices the locked file may be listed with: its `stat()` device and its
///        superblock's (mount_device()).
/// @param inode Inode of the locked file.
/// @return Holder's process ID, or 0 when none is listed.
/// @throws None.
[[nodiscard]] pid_t flock_holder(std::string_view locks, const std::vector<dev_t> &devices,
                                 ino_t inode) noexcept;

} // namespace alfs::runner
