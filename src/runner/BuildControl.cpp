#include "alfs/runner/BuildControl.hpp"

#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
// The handler may run on any thread of the process (the TUI and the job
// runner have several), and the flags are read on another: a volatile
// sig_atomic_t is only safe within one thread. Lock-free atomics are both
// async-signal-safe and safe across threads.
static_assert(std::atomic<int>::is_always_lock_free);
/// @brief Set by `SIGINT`; read between packages.
std::atomic<int> stop_flag = 0;
/// @brief Set by `SIGUSR1`; read after each package.
std::atomic<int> stop_after_package_flag = 0;

/// @brief Records a stop request; `SA_RESETHAND` makes a second `SIGINT` terminate.
/// @param signal_number Signal received.
/// @throws None. Async-signal-safe.
extern "C" void handle_build_signal(int signal_number)
{
    if (signal_number == SIGUSR1)
    {
        stop_after_package_flag = 1;
    }
    else
    {
        stop_flag = 1;
    }
}

/// @brief Installs one handler.
/// @param signal_number Signal.
/// @param flags `sigaction` flags.
/// @throws std::system_error If `sigaction` fails.
void install_handler(int signal_number, int flags)
{
    struct sigaction action = {};
    action.sa_handler = handle_build_signal;
    action.sa_flags = flags;
    sigemptyset(&action.sa_mask);
    if (::sigaction(signal_number, &action, nullptr) != 0)
    {
        throw std::system_error(errno, std::system_category(), "sigaction");
    }
}
} // namespace

void install_build_signal_handlers()
{
    install_handler(SIGINT, SA_RESETHAND | SA_RESTART);
    install_handler(SIGUSR1, SA_RESTART);
}

void request_build_stop() noexcept
{
    stop_flag = 1;
}

void request_stop_after_package() noexcept
{
    stop_after_package_flag = 1;
}

bool build_stop_requested() noexcept
{
    return stop_flag != 0;
}

bool stop_after_package_requested() noexcept
{
    return stop_after_package_flag != 0;
}

void reset_build_control() noexcept
{
    stop_flag = 0;
    stop_after_package_flag = 0;
}

namespace
{
/// @brief Finds the process holding an exclusive `flock` on a file through `/proc/locks`.
///
/// @details Lines look like `3: FLOCK  ADVISORY  WRITE 1234 08:02:131 0 EOF`
/// (major and minor device numbers in hex, the inode in decimal); a waiting
/// request has `->` after the number and is skipped.
/// @param device Device of the locked file.
/// @param inode Inode of the locked file.
/// @return Holder's process ID, or 0 when it is not listed.
/// @throws None.
pid_t flock_holder(dev_t device, ino_t inode) noexcept
{
    try
    {
        std::ifstream locks("/proc/locks");
        std::array<char, 64> wanted{};
        const int length =
            std::snprintf(wanted.data(), wanted.size(), "%02x:%02x:%llu", ::major(device),
                          ::minor(device), static_cast<unsigned long long>(inode));
        const std::string_view file(wanted.data(), static_cast<std::size_t>(std::max(length, 0)));
        std::string line;
        while (std::getline(locks, line))
        {
            std::istringstream fields(line);
            std::string number;
            std::string kind;
            std::string advisory;
            std::string access;
            std::string pid_text;
            std::string id;
            fields >> number >> kind;
            if (kind != "FLOCK")
                continue;
            fields >> advisory >> access >> pid_text >> id;
            if (access != "WRITE" || id != file)
                continue;
            pid_t pid = 0;
            if (std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), pid).ec ==
                std::errc{})
                return pid;
        }
    }
    catch (...)
    {
        // An unreadable /proc/locks only loses the process ID.
        return 0;
    }
    return 0;
}
} // namespace

std::optional<pid_t> target_lock_holder(const std::filesystem::path &rootfs)
{
    const int descriptor = ::open(rootfs.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0)
    {
        return std::nullopt;
    }
    int locked = 0;
    do
        locked = ::flock(descriptor, LOCK_SH | LOCK_NB);
    while (locked != 0 && errno == EINTR);
    const int lock_error = errno;
    struct stat status = {};
    const bool have_status = ::fstat(descriptor, &status) == 0;
    if (locked == 0)
        ::flock(descriptor, LOCK_UN);
    ::close(descriptor);
    // Only EWOULDBLOCK means another process holds the lock; any other
    // error tells nothing about a holder.
    if (locked == 0 || lock_error != EWOULDBLOCK)
    {
        return std::nullopt;
    }
    return have_status ? flock_holder(status.st_dev, status.st_ino) : 0;
}

} // namespace alfs::runner
