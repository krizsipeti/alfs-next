#include "alfs/runner/TargetSystem.hpp"

#include "alfs/core/ErrnoText.hpp"

#include <cerrno>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace alfs::runner
{
std::string_view target_mode_name(TargetMode mode)
{
    return mode == TargetMode::Live ? "live" : "staged";
}

bool is_host_root_directory(const std::filesystem::path &rootfs)
{
    const std::filesystem::path canonical =
        std::filesystem::weakly_canonical(std::filesystem::absolute(rootfs));
    return canonical == canonical.root_path();
}

TargetMode resolve_target_mode(const std::filesystem::path &rootfs, bool live_requested)
{
    const bool host_root = is_host_root_directory(rootfs);
    if (live_requested && !host_root)
        throw std::runtime_error(
            "--live works on the running system only; it cannot be combined with "
            "--rootfs " +
            rootfs.string() + ".");
    if (!live_requested && host_root)
        throw std::runtime_error(
            "Refusing to use the running system's / as a staged target. To install "
            "packages into this system itself, run as root with --live.");
    return live_requested ? TargetMode::Live : TargetMode::Staged;
}

void require_live_privileges(unsigned effective_uid)
{
    if (effective_uid != 0)
        throw std::runtime_error("--live changes the running system and must be run as root.");
}

std::filesystem::path alfs_state_directory(const std::filesystem::path &rootfs)
{
    return rootfs / "var" / "lib" / "alfs";
}

bool require_existing_system(const std::filesystem::path &rootfs)
{
    std::error_code error;
    const bool has_database =
        std::filesystem::is_regular_file(alfs_state_directory(rootfs) / "installed.json", error);
    if (has_database)
        return true;
    if (std::filesystem::is_regular_file(rootfs / "etc" / "passwd", error))
        return false;
    throw std::runtime_error(
        "No installed system was found at " + rootfs.string() +
        " (neither var/lib/alfs/installed.json nor etc/passwd exists). Build the "
        "base system with 'build' first, or pass the right --rootfs (--live for "
        "the running system).");
}

TargetLock::TargetLock(const std::filesystem::path &rootfs, TargetLockMode mode)
    : path_(alfs_state_directory(rootfs) / "lock")
{
    const bool shared = mode == TargetLockMode::Shared;
    if (shared)
    {
        descriptor_ = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor_ < 0 && errno == ENOENT)
            return; // no build ever ran here: nothing to wait for
    }
    else
    {
        std::filesystem::create_directories(path_.parent_path());
        descriptor_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    }
    if (descriptor_ < 0)
        throw std::runtime_error("Unable to open target lock " + path_.string() + ": " +
                                 core::errno_text(errno));
    int result = 0;
    do
    {
        result = ::flock(descriptor_, (shared ? LOCK_SH : LOCK_EX) | LOCK_NB);
    } while (result != 0 && errno == EINTR);
    if (result != 0)
    {
        const int lock_error = errno;
        ::close(descriptor_);
        descriptor_ = -1;
        if (lock_error == EWOULDBLOCK)
            throw std::runtime_error("Another alfs-builder process is working on " +
                                     rootfs.string() + " (lock " + path_.string() +
                                     "); wait for it to finish.");
        throw std::runtime_error("Unable to lock " + path_.string() + ": " +
                                 core::errno_text(lock_error));
    }
    if (shared)
        return; // the holder's PID in the file belongs to the last writer
    // Record the holder for diagnostics; the flock itself is the lock.
    if (::ftruncate(descriptor_, 0) == 0)
    {
        const std::string pid = std::to_string(::getpid()) + "\n";
        (void)(::write(descriptor_, pid.data(), pid.size()) == 0);
    }
}

TargetLock::~TargetLock()
{
    if (descriptor_ >= 0)
    {
        (void)::flock(descriptor_, LOCK_UN);
        ::close(descriptor_);
    }
}
} // namespace alfs::runner
