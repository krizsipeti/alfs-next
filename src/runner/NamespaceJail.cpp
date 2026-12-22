#include "alfs/runner/NamespaceJail.hpp"

#include "alfs/core/ChildDescriptors.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/runner/BuildControl.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Checks whether the chroot has a shell and dynamic loader for LD_PRELOAD.
///
/// @param rootfs Target root filesystem bound as the chroot.
/// @return True when a supported shell and a recognizable loader are present.
/// @throws None.
bool supports_dynamic_preload(const std::filesystem::path &rootfs)
{
    const std::array<std::filesystem::path, 4> shells = {
        rootfs / "bin" / "sh", rootfs / "bin" / "bash", rootfs / "usr" / "bin" / "sh",
        rootfs / "usr" / "bin" / "bash"};
    const bool shell_present =
        std::ranges::any_of(shells,
                            [](const std::filesystem::path &shell)
                            {
                                std::error_code error;
                                return std::filesystem::is_regular_file(shell, error) ||
                                       std::filesystem::is_symlink(shell, error);
                            });
    if (!shell_present)
        return false;

    const std::array<std::filesystem::path, 4> library_directories = {
        rootfs / "lib", rootfs / "lib64", rootfs / "usr" / "lib", rootfs / "usr" / "lib64"};
    for (const std::filesystem::path &directory : library_directories)
    {
        std::error_code error;
        std::filesystem::directory_iterator current(
            directory, std::filesystem::directory_options::skip_permission_denied, error);
        if (error)
            continue;

        const std::filesystem::directory_iterator end;
        while (current != end)
        {
            const std::string filename = current->path().filename().string();
            const bool loader_name = filename.starts_with("ld-linux") ||
                                     filename.starts_with("ld-musl") ||
                                     filename.starts_with("ld-") || filename == "ld.so" ||
                                     filename.starts_with("ld64.so");
            if (loader_name)
            {
                std::error_code exists_error;
                if (std::filesystem::exists(current->path(), exists_error) && !exists_error)
                    return true;
            }

            current.increment(error);
            if (error)
                break;
        }
    }
    return false;
}

/// @brief Returns the per-process ownership recorder, warning once when missing.
///
/// @return The prebuilt library path, or no value when it cannot be found.
/// @throws None; a missing recorder falls back to running without LD_PRELOAD.
const std::optional<std::filesystem::path> &cached_chown_shim()
{
    static const std::optional<std::filesystem::path> library =
        []() -> std::optional<std::filesystem::path>
    {
        std::filesystem::path path = ownership_recorder_path();
        if (!path.empty())
            return path;
        std::cerr << "[WARN] Rootless ownership recorder " << kOwnershipRecorderName
                  << " was not found next to alfs-builder or in its install "
                     "directory; staged files will be owned by root.\n";
        return std::nullopt;
    }();
    return library;
}

/// @brief Writes a complete buffer to a file descriptor.
///
/// @param descriptor Open file descriptor receiving the bytes.
/// @param buffer Data to write.
/// @param size Number of bytes to write.
/// @throws std::runtime_error If writing fails.
void write_all(int descriptor, const char *buffer, size_t size)
{
    size_t written = 0;
    while (written < size)
    {
        const ssize_t count = ::write(descriptor, buffer + written, size - written);
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("Unable to write captured build output.");
        }
        written += static_cast<size_t>(count);
    }
}

/// @brief Prepares a private regular file for chroot ownership records.
///
/// @param path Host-side path used by the build's ownership map.
/// @return Absolute normalized path to the prepared file.
/// @throws std::runtime_error If the file cannot be safely opened and restricted.
std::filesystem::path prepare_ownership_log(const std::filesystem::path &path)
{
    const std::filesystem::path absolute_path = std::filesystem::absolute(path).lexically_normal();
    std::filesystem::create_directories(absolute_path.parent_path());
    const int descriptor =
        ::open(absolute_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
               S_IRUSR | S_IWUSR);
    if (descriptor < 0)
        throw std::runtime_error("Unable to open ownership log " + absolute_path.string() + ": " +
                                 core::errno_text(errno));

    struct stat status{};
    const int stat_result = fstat(descriptor, &status);
    const int permission_result = fchmod(descriptor, S_IRUSR | S_IWUSR);
    const int close_result = ::close(descriptor);
    if (stat_result != 0 || !S_ISREG(status.st_mode) || permission_result != 0 || close_result != 0)
    {
        throw std::runtime_error("Ownership log must be a writable regular file: " +
                                 absolute_path.string());
    }
    return absolute_path;
}
/// @brief Gives the forked sandbox launcher default signal handling.
///
/// @details alfs-builder catches `SIGINT` and `SIGUSR1` and, with `--events`,
/// ignores `SIGPIPE`. A caught handler would keep the launcher alive on
/// Ctrl+C, and an ignored signal stays ignored across `execve`, so every
/// book command (`cmd | head`, test suites expecting `SIGPIPE`) would run
/// with it. Every signal is reset to its default action and unblocked.
/// Called in the forked child: only async-signal-safe calls.
/// @throws None.
void reset_signals_for_sandbox() noexcept
{
    struct sigaction action = {};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    for (int signal_number = 1; signal_number < NSIG; ++signal_number)
    {
        if (signal_number != SIGKILL && signal_number != SIGSTOP)
            (void)::sigaction(signal_number, &action, nullptr);
    }
    sigset_t unblocked;
    sigemptyset(&unblocked);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child has one thread.
    (void)::sigprocmask(SIG_SETMASK, &unblocked, nullptr);
}

/// @brief Kills every process that is currently a child of the calling process.
///
/// @details After a stop, processes bwrap left behind are reparented to the
/// subreaper; one that had not yet armed `--die-with-parent` would otherwise
/// keep running. Reads `/proc/thread-self/children`; without it the caller
/// just waits for them. Only async-signal-safe calls.
/// @throws None.
void kill_reparented_children() noexcept
{
    const int descriptor = ::open("/proc/thread-self/children", O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return;
    std::array<char, 4096> buffer{};
    pid_t child = 0;
    bool in_number = false;
    while (true)
    {
        const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        for (ssize_t index = 0; index < count; ++index)
        {
            const char character = buffer[static_cast<std::size_t>(index)];
            if (character >= '0' && character <= '9')
            {
                child = child * 10 + (character - '0');
                in_number = true;
            }
            else if (in_number)
            {
                (void)::kill(child, SIGKILL);
                child = 0;
                in_number = false;
            }
        }
    }
    if (in_number)
        (void)::kill(child, SIGKILL);
    ::close(descriptor);
}

/// @brief Starts bwrap below a subreaper that reaps the whole sandbox tree, then exits like bwrap.
///
/// @details With `--unshare-pid`, bwrap's own parent process does not reap
/// the namespace's init, so the init's memory would be lost to `wait4` of
/// bwrap. This process becomes a child subreaper, runs bwrap as its child,
/// and reaps every orphaned descendant before it exits, so its `ru_maxrss`
/// covers all commands. It exits with bwrap's status, or dies by bwrap's
/// signal. Called in the forked child: only async-signal-safe calls.
///
/// On `SIGINT` or `SIGTERM` it kills bwrap, then kills and reaps whatever
/// was reparented to it, and exits. It does not just die: bwrap might not
/// have armed its `--die-with-parent` yet, and the sandbox would then
/// outlive the build.
///
/// The launcher keeps `SIGINT`, `SIGTERM` and `SIGCHLD` blocked and takes
/// them with `sigwaitinfo()` after reaping what has exited. A handler that
/// sets a flag checked before a blocking `wait()` loses a signal that arrives
/// between the check and the call: the stop then waited for the package to
/// finish. A blocked signal stays pending until `sigwaitinfo()` takes it, so
/// none is lost, also before bwrap is started.
///
/// @param argv Null-terminated bwrap argument vector.
/// @param parent Process ID of alfs-next, taken before the fork.
/// @throws None (does not return).
[[noreturn]] void run_reaping_sandbox(char *const *argv, pid_t parent)
{
    // Follow alfs-next if it dies, as bwrap's --die-with-parent does.
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
        ::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
        _exit(126);
    sigset_t awaited;
    sigemptyset(&awaited);
    sigaddset(&awaited, SIGINT);
    sigaddset(&awaited, SIGTERM);
    sigaddset(&awaited, SIGCHLD);
    sigset_t unblocked;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked launcher has one thread.
    if (::sigprocmask(SIG_BLOCK, &awaited, &unblocked) != 0)
        _exit(126);
    const pid_t sandbox = ::fork();
    if (sandbox < 0)
        _exit(126);
    if (sandbox == 0)
    {
        // A blocked signal mask survives execve: bwrap and the book commands
        // get the launcher's original (empty) mask back.
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child has one thread.
        (void)::sigprocmask(SIG_SETMASK, &unblocked, nullptr);
        execvp(argv[0], argv);
        constexpr std::string_view kExecFailed = "bwrap: unable to execute the sandbox\n";
        (void)(::write(STDERR_FILENO, kExecFailed.data(), kExecFailed.size()) == 0);
        _exit(127);
    }
    int sandbox_status = 0;
    bool sandbox_reaped = false;
    bool stop_requested = false;
    bool sandbox_killed = false;
    while (true)
    {
        // Reap everything that has exited; done once no child is left.
        bool children_left = true;
        while (true)
        {
            int status = 0;
            const pid_t reaped = ::waitpid(-1, &status, WNOHANG);
            if (reaped > 0)
            {
                if (reaped == sandbox)
                {
                    sandbox_status = status;
                    sandbox_reaped = true;
                }
                continue;
            }
            if (reaped < 0 && errno == EINTR)
                continue;
            children_left = reaped == 0;
            break;
        }
        if (!children_left)
            break;
        if (stop_requested && !sandbox_killed)
        {
            // A reaped PID may already belong to another process: signal bwrap only while it is
            // unreaped, but still kill what was reparented to the launcher.
            if (!sandbox_reaped)
                (void)::kill(sandbox, SIGKILL);
            sandbox_killed = true;
        }
        if (sandbox_killed)
            kill_reparented_children();
        // Pending since the reaping above if anything happened meanwhile.
        const int received = ::sigwaitinfo(&awaited, nullptr);
        if (received == SIGINT || received == SIGTERM)
            stop_requested = true;
    }
    if (WIFSIGNALED(sandbox_status))
    {
        (void)std::signal(WTERMSIG(sandbox_status), SIG_DFL);
        (void)std::raise(WTERMSIG(sandbox_status));
    }
    _exit(WIFEXITED(sandbox_status) ? WEXITSTATUS(sandbox_status) : 126);
}

/// @brief Ends a running sandbox once a build stop was requested.
///
/// @details A `SIGINT` sent only to alfs-builder (not to its process group)
/// would otherwise leave the package running until it finishes. The
/// launcher kills bwrap when it gets `SIGTERM`; the signal is repeated about
/// once a second in case it arrived just before the launcher began waiting.
/// @param pid Sandbox launcher process.
/// @param last_sent When the signal was last sent; empty before the first.
/// @throws None.
void terminate_sandbox_on_stop(pid_t pid,
                               std::optional<std::chrono::steady_clock::time_point> &last_sent)
{
    if (!build_stop_requested())
        return;
    const auto now = std::chrono::steady_clock::now();
    if (last_sent && now - *last_sent < std::chrono::seconds(1))
        return;
    (void)::kill(pid, SIGTERM);
    last_sent = now;
}

/// @brief Waits for the sandbox process and reads its peak memory.
///
/// @details Polls with a short, growing interval instead of blocking, so a
/// stop request is noticed even though alfs-builder's handlers restart
/// interrupted system calls; quick commands still return within about a
/// millisecond.
///
/// @param pid Sandbox process.
/// @param peak_rss_kb Receives `ru_maxrss` (KiB) of the process and its reaped descendants.
/// @param stop_sent When the sandbox was last told to stop, if it was.
/// @return Raw wait status.
/// @throws std::runtime_error If waiting fails.
int wait_for_sandbox(pid_t pid, std::int64_t &peak_rss_kb,
                     std::optional<std::chrono::steady_clock::time_point> &stop_sent)
{
    constexpr long kFirstPollNs = 1'000'000L;
    constexpr long kLongestPollNs = 100'000'000L;
    int status = 0;
    rusage usage{};
    long interval_ns = kFirstPollNs;
    while (true)
    {
        const pid_t reaped = ::wait4(pid, &status, WNOHANG, &usage);
        if (reaped == pid)
            break;
        if (reaped < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("waitpid() failed for build sandbox");
        }
        terminate_sandbox_on_stop(pid, stop_sent);
        const timespec pause{.tv_sec = 0, .tv_nsec = interval_ns};
        (void)::nanosleep(&pause, nullptr);
        interval_ns = std::min(interval_ns * 2, kLongestPollNs);
    }
    // glibc declares ru_maxrss inside a union (for x32); it is a plain field.
    peak_rss_kb = static_cast<std::int64_t>(
        usage.ru_maxrss); // NOLINT(cppcoreguidelines-pro-type-union-access)
    return status;
}

/// @brief Removes an empty mount point created in the rootfs for one run.
class ScopedMountPoint
{
public:
    /// @brief Takes over a mount point created for this run.
    /// @param path Host path of the empty file.
    /// @throws None.
    explicit ScopedMountPoint(std::filesystem::path path)
        : path_(std::move(path))
    {
    }
    ScopedMountPoint(const ScopedMountPoint &) = delete;
    ScopedMountPoint &operator=(const ScopedMountPoint &) = delete;
    ScopedMountPoint(ScopedMountPoint &&) = delete;
    ScopedMountPoint &operator=(ScopedMountPoint &&) = delete;

    /// @brief Removes the file unless something wrote to it.
    /// @throws None.
    ~ScopedMountPoint()
    {
        // lstat: a link put in its place is never followed.
        struct stat info{};
        if (::lstat(path_.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 0)
            (void)::unlink(path_.c_str());
    }

private:
    std::filesystem::path path_;
};

/// @brief Chooses where the chroot sees the ownership recorder.
///
/// @details Host AppArmor profiles that attach by path (Ubuntu's `locale`
/// and `hostname`) also confine the target's programs of that name in the
/// sandbox; they may map libraries from `/usr/lib/**.so*`, not from `/tmp`.
/// So the recorder goes to `/usr/lib/.alfs-chown-shim.so` (ldconfig ignores
/// names without `lib`) on an empty mount point created for the run and
/// removed afterwards, as is an empty one a crashed run left behind. Without
/// a real `/usr/lib` directory, or when a non-empty file has that name, it
/// stays in the sandbox's `/tmp`.
///
/// @param rootfs Normalized rootfs path.
/// @param mount_point Receives the mount point to remove after the run.
/// @return In-chroot path of the recorder; `/tmp/.alfs-chown-shim.so` when the
///         mount point cannot be created (for example a read-only `/usr/lib`).
/// @throws None.
std::string ownership_shim_destination(const std::filesystem::path &rootfs,
                                       std::optional<ScopedMountPoint> &mount_point)
{
    std::string library_path = "/usr/lib/.alfs-chown-shim.so";
    std::error_code error;
    if (!std::filesystem::is_directory(
            std::filesystem::symlink_status(rootfs / "usr" / "lib", error)))
        return "/tmp/.alfs-chown-shim.so";
    const std::filesystem::path target = rootfs / "usr" / "lib" / ".alfs-chown-shim.so";
    const std::filesystem::file_status status = std::filesystem::symlink_status(target, error);
    if (!std::filesystem::exists(status))
    {
        const int descriptor =
            ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (descriptor < 0)
            return "/tmp/.alfs-chown-shim.so";
        ::close(descriptor);
    }
    else if (!std::filesystem::is_regular_file(status) ||
             std::filesystem::file_size(target, error) != 0 || error)
        return "/tmp/.alfs-chown-shim.so";
    mount_point.emplace(target);
    return library_path;
}

/// @brief Bubblewrap arguments that give a networked chroot run the host's DNS settings.
struct ResolverBind
{
    /// @brief `--ro-bind` arguments; empty when the host has no resolver file.
    std::vector<std::string> args;
    /// @brief Empty mount point created in the rootfs, to remove after the run.
    std::optional<std::filesystem::path> created;
};

/// @brief Plans the bind of the host's `/etc/resolv.conf` into a chroot.
///
/// @details The target's own file is never written: a regular file is
/// covered by the bind; a symbolic link into `/run` (a tmpfs in the sandbox)
/// is served at its destination; a missing file gets an empty mount point
/// that the caller removes after the run.
///
/// @param rootfs Normalized rootfs path.
/// @return Arguments to append after `/run` is mounted.
/// @throws std::runtime_error If the mount point cannot be created.
ResolverBind resolver_bind(const std::filesystem::path &rootfs)
{
    std::error_code error;
    const std::filesystem::path host = std::filesystem::canonical("/etc/resolv.conf", error);
    if (error || !std::filesystem::is_regular_file(host, error))
        return {};
    const std::filesystem::path target = rootfs / "etc" / "resolv.conf";
    const std::filesystem::file_status status = std::filesystem::symlink_status(target, error);
    std::filesystem::path destination = "/etc/resolv.conf";
    ResolverBind bind;
    if (std::filesystem::is_symlink(status))
    {
        const std::filesystem::path link = std::filesystem::read_symlink(target, error);
        const std::filesystem::path resolved =
            (std::filesystem::path("/etc") / link).lexically_normal();
        const std::filesystem::path relative = resolved.lexically_relative("/run");
        // A file below /run; a link to /run itself would cover the whole directory.
        if (!relative.empty() && relative != "." && *relative.begin() != "..")
            destination = resolved;
        else if (relative == "." ||
                 !std::filesystem::exists(rootfs / resolved.relative_path(), error))
            return {};
    }
    else if (!std::filesystem::exists(status))
    {
        std::filesystem::create_directories(target.parent_path(), error);
        const int descriptor =
            ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (descriptor < 0)
            throw std::runtime_error("Unable to create the resolver mount point " +
                                     target.string() + ": " + core::errno_text(errno));
        ::close(descriptor);
        bind.created = target;
    }
    bind.args = {"--ro-bind", host.string(), destination.string()};
    return bind;
}
} // namespace

/// @brief Stores the target root filesystem path used by the sandbox.
///
/// @param rootfs_dir Target filesystem writable by the build.
/// @param ownership_log_path Host file receiving in-chroot ownership updates.
std::filesystem::path ownership_recorder_path()
{
    std::vector<std::filesystem::path> candidates;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
    if (const char *override_path = std::getenv("ALFS_CHOWN_SHIM");
        override_path != nullptr && *override_path != '\0')
        candidates.emplace_back(override_path);
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error)
    {
        const std::filesystem::path directory = executable.parent_path();
        candidates.push_back(directory / kOwnershipRecorderName);
        candidates.push_back(directory / ".." / "libexec" / "alfs-next" / kOwnershipRecorderName);
        candidates.push_back(directory / ".." / "lib" / "alfs-next" / kOwnershipRecorderName);
    }
#ifdef ALFS_CHOWN_SHIM_INSTALL_PATH
    candidates.emplace_back(ALFS_CHOWN_SHIM_INSTALL_PATH);
#endif
#ifdef ALFS_CHOWN_SHIM_BUILD_PATH
    candidates.emplace_back(ALFS_CHOWN_SHIM_BUILD_PATH);
#endif
    for (const std::filesystem::path &candidate : candidates)
    {
        std::error_code status_error;
        if (std::filesystem::is_regular_file(candidate, status_error))
            return std::filesystem::absolute(candidate).lexically_normal();
    }
    return {};
}

std::filesystem::path bundled_bubblewrap_path()
{
    std::vector<std::filesystem::path> candidates;
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error)
    {
        const std::filesystem::path directory = executable.parent_path();
        candidates.push_back(directory / "libexec" / "alfs-next" / "bwrap");
        candidates.push_back(directory / ".." / "libexec" / "alfs-next" / "bwrap");
        candidates.push_back(directory / ".." / "lib" / "alfs-next" / "bwrap");
    }
#ifdef ALFS_BWRAP_INSTALL_PATH
    candidates.emplace_back(ALFS_BWRAP_INSTALL_PATH);
#endif
#ifdef ALFS_BWRAP_BUILD_PATH
    candidates.emplace_back(ALFS_BWRAP_BUILD_PATH);
#endif
    for (const std::filesystem::path &candidate : candidates)
    {
        struct stat info{};
        if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            (info.st_mode & S_ISUID) == 0 && ::access(candidate.c_str(), X_OK) == 0)
            return std::filesystem::absolute(candidate).lexically_normal();
    }
    return {};
}

std::filesystem::path bubblewrap_program_path(std::string_view search_path)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
    if (const char *override_path = std::getenv("ALFS_BWRAP");
        override_path != nullptr && *override_path != '\0')
        return override_path;
    if (std::filesystem::path bundled = bundled_bubblewrap_path(); !bundled.empty())
        return bundled;
    std::string path_list(search_path);
    if (path_list.empty())
    {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
        const char *path = std::getenv("PATH");
        path_list = path != nullptr ? path : "/usr/local/bin:/usr/bin:/bin";
    }
    std::size_t start = 0;
    while (start <= path_list.size())
    {
        std::size_t end = path_list.find(':', start);
        if (end == std::string::npos)
            end = path_list.size();
        if (end > start)
        {
            const std::filesystem::path candidate =
                std::filesystem::path(path_list.substr(start, end - start)) / "bwrap";
            struct stat info{};
            // A directory named bwrap passes X_OK too.
            if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
                ::access(candidate.c_str(), X_OK) == 0)
                return candidate;
        }
        start = end + 1;
    }
    return "bwrap";
}

NamespaceJail::NamespaceJail(std::filesystem::path rootfs_dir,
                             std::filesystem::path ownership_log_path,
                             std::filesystem::path sources_dir, bool live_system)
    : rootfs_dir_(std::move(rootfs_dir))
    , ownership_log_path_(std::move(ownership_log_path))
    , sources_dir_(std::move(sources_dir))
    , live_system_(live_system)
{
}

void NamespaceJail::set_overlay_mounts(std::vector<OverlayMount> mounts)
{
    overlay_mounts_ = std::move(mounts);
}

std::vector<std::string>
NamespaceJail::root_mount_arguments(const std::filesystem::path &rootfs) const
{
    if (overlay_mounts_.empty())
        return {"--bind", rootfs.string(), "/"};
    std::vector<std::string> args;
    for (const OverlayMount &mount : overlay_mounts_)
        args.insert(args.end(), {"--overlay-src", mount.lower.string(), "--overlay",
                                 mount.upper.string(), mount.work.string(), mount.destination});
    return args;
}

std::vector<std::string> NamespaceJail::namespace_arguments(core::ExecContext context) const
{
    std::vector<std::string> args;
    if (!live_system_)
    {
        args = {bubblewrap_program_path().string(),
                "--unshare-all",
                "--unshare-user",
                "--disable-userns",
                "--die-with-parent",
                "--new-session"};
        if (network_)
            args.insert(args.begin() + 2, "--share-net");
        return args;
    }
    if (context == core::ExecContext::HostCrossUser)
        throw std::runtime_error("Cross-toolchain (host) steps cannot run in live mode.");
    // The running system is changed by the real root user: no user
    // namespace, so chown/chgrp to any system account really happens.
    args = {bubblewrap_program_path().string(),
            "--unshare-ipc",
            "--unshare-pid",
            "--unshare-uts",
            "--unshare-cgroup-try",
            "--die-with-parent",
            "--new-session"};
    if (!network_)
        args.insert(args.begin() + 3, "--unshare-net");
    return args;
}

/// @brief Executes commands inside a Bubblewrap namespace and captures their output.
///
/// HostCrossUser mode provides writable temporary filesystems at /tmp and
/// /dev/shm and an empty /run, which hides the sockets the host keeps there, while
/// preserving writable rootfs and external work directories.
/// ChrootRoot mode optionally preloads the prebuilt ownership recorder for rootless
/// user namespaces. The exported LFS path is normalized without a trailing separator.
/// The sandbox reads standard input from /dev/null, so commands that prompt get EOF.
///
/// @param context Host-cross-user or chroot execution context.
/// @param script Commands to execute with bash.
/// @param env Environment variables for the commands.
/// @param workdir Working directory inside the sandbox.
/// @param env_preamble Optional host-cross environment setup.
/// @param log_file Optional file receiving combined command output.
/// @param verbose Whether command output is also streamed to the terminal.
/// @return Process exit status, or -1 if the process did not exit normally.
/// @throws std::runtime_error If process creation, output capture, or waiting fails.
int NamespaceJail::run_in_context(core::ExecContext context, const std::string &script,
                                  const std::map<std::string, std::string> &env,
                                  const std::filesystem::path &workdir,
                                  const std::string &env_preamble,
                                  const std::filesystem::path &log_file, bool verbose) const
{
    std::filesystem::path rootfs = std::filesystem::absolute(rootfs_dir_).lexically_normal();
    while (rootfs != rootfs.root_path() && rootfs.filename().empty())
    {
        rootfs = rootfs.parent_path();
    }
    std::optional<std::filesystem::path> ownership_shim;
    std::optional<std::filesystem::path> ownership_log;
    if (context == core::ExecContext::ChrootRoot && !live_system_ && !ownership_log_path_.empty())
    {
        ownership_log = prepare_ownership_log(ownership_log_path_);
        if (supports_dynamic_preload(rootfs))
            ownership_shim = cached_chown_shim();
    }
    std::vector<std::string> args = namespace_arguments(context);
    std::filesystem::path host_workdir;

    if (context == core::ExecContext::HostCrossUser)
    {
        args.insert(args.end(), {"--ro-bind", "/", "/"});
        // The host's /run holds the session bus (and through it the systemd
        // user manager), the gpg and ssh agents, and container engines. A
        // socket on a read-only mount still accepts connections, so /run is
        // empty; a rootfs or working directory below it is bound again below.
        args.insert(args.end(), {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp", "--tmpfs",
                                 "/dev/shm", "--tmpfs", "/run"});
        if (!workdir.empty())
        {
            host_workdir = std::filesystem::absolute(workdir).lexically_normal();
            const std::filesystem::path relative_workdir = host_workdir.lexically_relative(rootfs);
            const bool workdir_inside_rootfs =
                !relative_workdir.empty() && *relative_workdir.begin() != "..";
            if (!workdir_inside_rootfs)
                args.insert(args.end(), {"--bind", host_workdir.string(), host_workdir.string()});
        }
        args.insert(args.end(), {"--bind", rootfs.string(), rootfs.string()});
    }
    else
    {
        std::filesystem::create_directories(rootfs / "proc");
        std::filesystem::create_directories(rootfs / "dev" / "shm");
        std::filesystem::create_directories(rootfs / "tmp");
        std::filesystem::create_directories(rootfs / "run");
        if (std::filesystem::exists("/sys"))
            std::filesystem::create_directories(rootfs / "sys");

        const std::vector<std::string> root_mount = root_mount_arguments(rootfs);
        args.insert(args.end(), root_mount.begin(), root_mount.end());
        if (std::filesystem::exists("/sys"))
            args.insert(args.end(), {"--ro-bind", "/sys", "/sys"});
        // Build steps always see their sources at /sources; with overlays
        // the build trees must bypass the capture, so bind them directly.
        if (!sources_dir_.empty())
        {
            const std::filesystem::path sources =
                std::filesystem::absolute(sources_dir_).lexically_normal();
            if (!overlay_mounts_.empty() || sources != (rootfs / "sources").lexically_normal())
            {
                std::filesystem::create_directories(sources);
                args.insert(args.end(), {"--bind", sources.string(), "/sources"});
            }
        }
    }

    if (!build_tree_mount_.empty() && !sources_dir_.empty())
    {
        const std::filesystem::path sources =
            std::filesystem::absolute(sources_dir_).lexically_normal();
        const std::filesystem::path name = build_tree_mount_.filename();
        std::filesystem::create_directories(sources / name);
        const std::filesystem::path destination = context == core::ExecContext::HostCrossUser
                                                      ? sources / name
                                                      : std::filesystem::path("/sources") / name;
        args.insert(args.end(), {"--bind", build_tree_mount_.string(), destination.string()});
    }

    std::string shim_path;
    std::optional<ScopedMountPoint> shim_mount_point;
    if (context != core::ExecContext::HostCrossUser)
    {
        args.insert(args.end(), {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp", "--tmpfs",
                                 "/run", "--tmpfs", "/dev/shm"});
        if (ownership_shim)
        {
            shim_path = ownership_shim_destination(rootfs, shim_mount_point);
            args.insert(args.end(), {"--ro-bind", ownership_shim->string(), shim_path});
        }
        if (ownership_log)
        {
            args.insert(args.end(),
                        {"--bind", ownership_log->string(), "/tmp/.alfs-ownership.tsv"});
        }
    }
    std::optional<ScopedMountPoint> resolver_mount_point;
    if (network_ && !live_system_ && context != core::ExecContext::HostCrossUser)
    {
        ResolverBind resolver = resolver_bind(rootfs);
        if (resolver.created)
            resolver_mount_point.emplace(*resolver.created);
        args.insert(args.end(), resolver.args.begin(), resolver.args.end());
    }

    args.insert(args.end(), {"--clearenv"});
    if (context == core::ExecContext::HostCrossUser)
    {
        args.insert(args.end(), {"--setenv", "PATH", "/usr/bin:/usr/sbin:/bin:/sbin"});
        args.insert(args.end(), {"--setenv", "HOME", "/root"});
        args.insert(args.end(), {"--setenv", "LFS", rootfs.string()});
    }
    else
    {
        args.insert(args.end(), {"--setenv", "PATH",
                                 "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                                 "--setenv", "HOME", "/root", "--setenv", "TERM", "xterm-256color",
                                 "--setenv", "PS1", R"((lfs chroot) \u:\w\$ )"});
    }
    std::map<std::string, std::string> sandbox_env = env;
    if (ownership_shim)
    {
        const auto preload = sandbox_env.find("LD_PRELOAD");
        if (preload == sandbox_env.end() || preload->second.empty())
            sandbox_env["LD_PRELOAD"] = shim_path;
        else
            preload->second = shim_path + ":" + preload->second;
    }
    if (ownership_log)
        sandbox_env["ALFS_OWNERSHIP_LOG"] = "/tmp/.alfs-ownership.tsv";
    for (const auto &[key, value] : sandbox_env)
    {
        std::string environment_value = value;
        if (key == "LFS")
        {
            while (environment_value.size() > 1 && environment_value.back() == '/')
            {
                environment_value.pop_back();
            }
        }
        args.insert(args.end(), {"--setenv", key, environment_value});
    }
    if (!workdir.empty())
        args.insert(args.end(),
                    {"--chdir", context == core::ExecContext::HostCrossUser ? host_workdir.string()
                                                                            : workdir.string()});
    // Live mode has no user namespace, so --uid/--gid are unavailable:
    // root steps already run as root, unprivileged ones drop privileges.
    // Root of a rootless chroot also bypasses file permissions like real root
    // (`groupadd` rewrites the 0400 /etc/gshadow). Only the caller's own UID
    // is mapped, so this grants nothing beyond the caller's own files.
    if (!live_system_ && context == core::ExecContext::ChrootRoot)
        args.insert(args.end(), {"--uid", "0", "--gid", "0", "--cap-add", "CAP_DAC_OVERRIDE",
                                 "--cap-add", "CAP_DAC_READ_SEARCH", "--cap-add", "CAP_FOWNER"});
    else if (!live_system_ && context == core::ExecContext::ChrootUnprivileged)
        args.insert(args.end(), {"--uid", "65534", "--gid", "65534"});
    std::string command = "set -e\n";
    if (context == core::ExecContext::ChrootRoot ||
        context == core::ExecContext::ChrootUnprivileged)
    {
        command += std::string(kProfilePathFunctions);
        command += "if [ -d /etc/profile.d ]; then\n"
                   "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                   "    if [ -r \"$_alfs_profile\" ]; then\n"
                   "      . \"$_alfs_profile\" || true\n"
                   "    fi\n"
                   "  done\n"
                   "  unset _alfs_profile\n"
                   "fi\n"
                   // Builds run in the C locale; i18n.sh is for login shells.
                   "unset LANG LANGUAGE ${!LC_@}\n"
                   "set -e\n";
    }
    if (context == core::ExecContext::HostCrossUser && !env_preamble.empty())
        command += "export LFS\n" + env_preamble + "\n";
    command += script;
    args.emplace_back("--");
    if (live_system_ && context == core::ExecContext::ChrootUnprivileged)
        args.insert(args.end(), {"setpriv", "--reuid=65534", "--regid=65534", "--clear-groups"});
    args.insert(args.end(), {"/bin/bash", "--noprofile", "--norc", "-c", std::move(command)});

    int log_descriptor = -1;
    std::array<int, 2> output_pipe{-1, -1};
    if (!log_file.empty())
    {
        log_descriptor =
            ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (log_descriptor < 0)
            throw std::runtime_error("Unable to open package log " + log_file.string() + ".");
        if (verbose && pipe2(output_pipe.data(), O_CLOEXEC) != 0)
        {
            ::close(log_descriptor);
            throw std::runtime_error("Unable to create build output pipe.");
        }
    }

    // Built before fork(): the child may only make async-signal-safe calls,
    // and another thread (the progress display) may hold the allocator lock.
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (auto &arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);

    const pid_t parent_pid = ::getpid();
    const pid_t pid = fork();
    if (pid < 0)
    {
        if (log_descriptor >= 0)
            ::close(log_descriptor);
        if (output_pipe[0] >= 0)
        {
            ::close(output_pipe[0]);
            ::close(output_pipe[1]);
        }
        throw std::runtime_error("fork() failed in build sandbox");
    }
    if (pid == 0)
    {
        // Book commands run unattended: a prompt or `read` must see EOF instead of
        // waiting on the terminal of alfs-builder. Heredocs still supply their own stdin.
        const int null_descriptor = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (null_descriptor < 0 || dup2(null_descriptor, STDIN_FILENO) < 0)
            _exit(126);
        if (null_descriptor != STDIN_FILENO)
            ::close(null_descriptor);
        if (log_descriptor >= 0)
        {
            if (verbose)
            {
                ::close(output_pipe[0]);
                if (dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
                    dup2(output_pipe[1], STDERR_FILENO) < 0)
                    _exit(126);
                ::close(output_pipe[1]);
            }
            else if (dup2(log_descriptor, STDOUT_FILENO) < 0 ||
                     dup2(log_descriptor, STDERR_FILENO) < 0)
            {
                _exit(126);
            }
            ::close(log_descriptor);
        }
        // Book commands expect umask 022, which LFS sets for the lfs user. A
        // host login umask of 002 (Ubuntu, Fedora) would otherwise leave
        // /etc/passwd, /usr/bin programs and /boot group-writable.
        (void)::umask(S_IWGRP | S_IWOTH);
        // bwrap hands every open descriptor on into the sandbox, and the
        // launcher below stays alive for the whole build: keep nothing but
        // the standard three, whatever another thread opened meanwhile.
        core::close_descriptors_from(3);
        reset_signals_for_sandbox();
        run_reaping_sandbox(argv.data(), parent_pid);
    }
    if (log_descriptor >= 0 && !verbose)
        ::close(log_descriptor);
    std::exception_ptr capture_failure;
    std::optional<std::chrono::steady_clock::time_point> stop_sent;
    if (verbose && output_pipe[1] >= 0)
    {
        ::close(output_pipe[1]);
        std::array<char, 4096> buffer{};
        while (true)
        {
            // Checked on every pass: a command that prints without pause
            // keeps poll() ready and must still see a stop request.
            terminate_sandbox_on_stop(pid, stop_sent);
            // poll() is never restarted by SA_RESTART, so a stop request is seen here.
            pollfd readable{.fd = output_pipe[0], .events = POLLIN, .revents = 0};
            const int ready = ::poll(&readable, 1, 200);
            if (ready <= 0)
            {
                if (ready < 0 && errno != EINTR)
                {
                    capture_failure = std::make_exception_ptr(
                        std::runtime_error("Unable to capture build command output."));
                    break;
                }
                continue;
            }
            const ssize_t count = ::read(output_pipe[0], buffer.data(), buffer.size());
            if (count == 0)
                break;
            if (count < 0)
            {
                if (errno == EINTR)
                    continue;
                capture_failure = std::make_exception_ptr(
                    std::runtime_error("Unable to capture build command output."));
                break;
            }
            const auto byte_count = static_cast<size_t>(count);
            if (!capture_failure)
            {
                try
                {
                    write_all(log_descriptor, buffer.data(), byte_count);
                    write_all(STDOUT_FILENO, buffer.data(), byte_count);
                }
                catch (...)
                {
                    capture_failure = std::current_exception();
                }
            }
        }
        ::close(output_pipe[0]);
        ::close(log_descriptor);
    }
    const int status = wait_for_sandbox(pid, last_peak_rss_kb_, stop_sent);
    if (capture_failure)
        std::rethrow_exception(capture_failure);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
} // namespace alfs::runner
