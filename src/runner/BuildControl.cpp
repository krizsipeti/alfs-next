#include "alfs/runner/BuildControl.hpp"

#include "alfs/runner/TargetSystem.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
/// @brief Set by `SIGINT`; read between packages.
volatile std::sig_atomic_t stop_flag = 0;
/// @brief Set by `SIGUSR1`; read after each package.
volatile std::sig_atomic_t stop_after_package_flag = 0;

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

std::optional<pid_t> target_lock_holder(const std::filesystem::path &rootfs)
{
    const std::filesystem::path path = alfs_state_directory(rootfs) / "lock";
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0)
    {
        return std::nullopt;
    }
    int locked = 0;
    do
        locked = ::flock(descriptor, LOCK_SH | LOCK_NB);
    while (locked != 0 && errno == EINTR);
    // Only EWOULDBLOCK means another process holds the lock; any other
    // error tells nothing about a holder.
    if (locked == 0 || errno != EWOULDBLOCK)
    {
        if (locked == 0)
            ::flock(descriptor, LOCK_UN);
        ::close(descriptor);
        return std::nullopt;
    }
    std::array<char, 32> buffer{};
    const ssize_t length = ::read(descriptor, buffer.data(), buffer.size() - 1);
    ::close(descriptor);
    pid_t pid = 0;
    if (length > 0)
    {
        // The lock file holds the decimal process ID, possibly after white space.
        std::string_view text(buffer.data(), static_cast<std::size_t>(length));
        text.remove_prefix(std::min(text.find_first_not_of(" \t\r\n"), text.size()));
        if (std::from_chars(text.data(), text.data() + text.size(), pid).ec != std::errc{})
            pid = 0;
    }
    return pid;
}

} // namespace alfs::runner
