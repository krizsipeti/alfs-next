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
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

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

std::optional<dev_t> mount_device(std::string_view mountinfo, std::string_view mount_id) noexcept
{
    try
    {
        std::istringstream lines{std::string(mountinfo)};
        for (std::string line; std::getline(lines, line);)
        {
            std::istringstream fields(line);
            std::string id;
            std::string parent;
            std::string device;
            fields >> id >> parent >> device;
            const std::size_t colon = device.find(':');
            if (id != mount_id || colon == std::string::npos)
                continue;
            unsigned int major_number = 0;
            unsigned int minor_number = 0;
            const char *separator = device.data() + colon;
            const char *end = device.data() + device.size();
            const auto major_read = std::from_chars(device.data(), separator, major_number);
            const auto minor_read = std::from_chars(separator + 1, end, minor_number);
            if (major_read.ec == std::errc{} && major_read.ptr == separator &&
                minor_read.ec == std::errc{} && minor_read.ptr == end)
                return ::makedev(major_number, minor_number);
        }
    }
    catch (...)
    {
        // Out of memory only loses the device.
        return std::nullopt;
    }
    return std::nullopt;
}

pid_t flock_holder(std::string_view locks, const std::vector<dev_t> &devices, ino_t inode) noexcept
{
    try
    {
        std::vector<std::string> wanted;
        for (const dev_t device : devices)
        {
            std::array<char, 64> text{};
            const int length =
                std::snprintf(text.data(), text.size(), "%02x:%02x:%llu", ::major(device),
                              ::minor(device), static_cast<unsigned long long>(inode));
            if (length > 0 && static_cast<std::size_t>(length) < text.size())
                wanted.emplace_back(text.data(), static_cast<std::size_t>(length));
        }
        std::istringstream lines{std::string(locks)};
        for (std::string line; std::getline(lines, line);)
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
            if (access != "WRITE" || std::ranges::find(wanted, id) == wanted.end())
                continue;
            pid_t pid = 0;
            if (std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), pid).ec ==
                std::errc{})
                return pid;
        }
    }
    catch (...)
    {
        // Out of memory only loses the process ID.
        return 0;
    }
    return 0;
}

namespace
{
/// @brief Reads a whole file of /proc, whose size `stat()` does not report.
/// @param path File to read.
/// @return Its text, empty when it cannot be read.
/// @throws std::bad_alloc If memory runs out.
std::string read_proc_text(const std::string &path)
{
    std::ifstream stream(path);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// @brief Finds the superblock device that `/proc/locks` names for a file opened by descriptor.
/// @details The descriptor's mount ID comes from `/proc/self/fdinfo`, the device from
/// mount_device().
/// @param descriptor Open descriptor.
/// @return The device, or no value when either file cannot be read.
/// @throws None.
std::optional<dev_t> superblock_device(int descriptor) noexcept
{
    try
    {
        constexpr std::string_view kMountId = "mnt_id:";
        std::istringstream fdinfo(
            read_proc_text("/proc/self/fdinfo/" + std::to_string(descriptor)));
        for (std::string line; std::getline(fdinfo, line);)
        {
            if (!line.starts_with(kMountId))
                continue;
            std::string mount_id;
            std::istringstream(line.substr(kMountId.size())) >> mount_id;
            return mount_device(read_proc_text("/proc/self/mountinfo"), mount_id);
        }
    }
    catch (...)
    {
        // An unreadable /proc only loses the process ID.
        return std::nullopt;
    }
    return std::nullopt;
}

/// @brief Finds the holder of an exclusive `flock` on a file in `/proc/locks`.
/// @param status `stat()` of the locked file.
/// @param superblock Device of its file system's superblock, when known.
/// @return Holder's process ID, or 0 when it is not listed or `/proc/locks` cannot be read.
/// @throws None.
pid_t listed_flock_holder(const struct stat &status, std::optional<dev_t> superblock) noexcept
{
    try
    {
        std::vector<dev_t> devices = {status.st_dev};
        if (superblock && *superblock != status.st_dev)
            devices.push_back(*superblock);
        return flock_holder(read_proc_text("/proc/locks"), devices, status.st_ino);
    }
    catch (...)
    {
        return 0;
    }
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
    // Only EWOULDBLOCK means another process holds the lock; any other
    // error tells nothing about a holder.
    const bool held = locked != 0 && lock_error == EWOULDBLOCK;
    struct stat status = {};
    const bool have_status = held && ::fstat(descriptor, &status) == 0;
    // Looked up while the descriptor is open: on btrfs /proc/locks names another device.
    const std::optional<dev_t> superblock =
        have_status ? superblock_device(descriptor) : std::nullopt;
    if (locked == 0)
        ::flock(descriptor, LOCK_UN);
    ::close(descriptor);
    if (!held)
    {
        return std::nullopt;
    }
    return have_status ? listed_flock_holder(status, superblock) : 0;
}

} // namespace alfs::runner
