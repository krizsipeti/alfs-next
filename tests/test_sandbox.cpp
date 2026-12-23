#include "alfs/core/ExecContext.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OwnershipMap.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
using alfs::test::require;

/// @brief Listens on an abstract UNIX socket in the network namespace of the test process.
///
/// @details The kernel picks the name (autobind): five hex digits, free in the
/// namespace, so parallel runs never collide. Connections are queued, never accepted.
class AbstractListener
{
public:
    /// @brief Binds a stream socket to a free abstract name and listens on it.
    /// @throws std::runtime_error If the socket cannot be set up.
    AbstractListener()
        : descriptor_(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0))
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        socklen_t length = sizeof(address);
        // Binding only the address family autobinds: the kernel picks the name.
        const bool listening =
            descriptor_ >= 0 &&
            ::bind(descriptor_, reinterpret_cast<const sockaddr *>(&address),
                   sizeof(sa_family_t)) == 0 &&
            ::listen(descriptor_, 8) == 0 &&
            ::getsockname(descriptor_, reinterpret_cast<sockaddr *>(&address), &length) == 0 &&
            length > offsetof(sockaddr_un, sun_path) + 1;
        if (!listening)
        {
            if (descriptor_ >= 0)
                ::close(descriptor_);
            throw std::runtime_error("Unable to listen on an abstract UNIX socket.");
        }
        name_.assign(&address.sun_path[1], length - offsetof(sockaddr_un, sun_path) - 1);
    }

    AbstractListener(const AbstractListener &) = delete;
    AbstractListener &operator=(const AbstractListener &) = delete;
    AbstractListener(AbstractListener &&) = delete;
    AbstractListener &operator=(AbstractListener &&) = delete;

    /// @brief Closes the socket, which frees its name.
    ~AbstractListener() { ::close(descriptor_); }

    /// @brief Returns the socket's name without the leading NUL byte.
    /// @return Five hex digits.
    /// @throws None.
    [[nodiscard]] const std::string &name() const { return name_; }

    /// @brief Connects to the socket from the test process itself.
    /// @return True when the connection is made.
    /// @throws None.
    [[nodiscard]] bool reachable_here() const
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::size_t copied = name_.copy(&address.sun_path[1], sizeof(address.sun_path) - 1);
        const int client = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const bool connected =
            client >= 0 &&
            ::connect(client, reinterpret_cast<const sockaddr *>(&address),
                      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + copied)) == 0;
        if (client >= 0)
            ::close(client);
        return connected;
    }

private:
    int descriptor_;   ///< The listening socket.
    std::string name_; ///< Its abstract name without the leading NUL byte.
};

/// @brief Keeps networked steps off the abstract UNIX sockets of the host's network namespace.
///
/// @details Abstract socket names (an X server's `@/tmp/.X11-unix/X0`) belong to the
/// network namespace, not to the file system, so an empty /tmp and /run do not hide
/// them. An offline step has a network namespace of its own; a networked one shares
/// the host's, and Landlock (ABI 6, Linux 6.12) keeps it off the sockets created
/// outside the sandbox, while those made inside stay usable. The probe, built by
/// CMake, exits 0 when it connects, 1 when no socket has the name, and 2 when the
/// connection is denied.
/// @throws std::runtime_error If a check fails.
void test_networked_abstract_sockets()
{
    namespace fs = std::filesystem;
    using alfs::core::ExecContext;
    const alfs::test::TempDir temp("alfs-next-abstract-sockets");
    const fs::path rootfs = temp / "rootfs";
    test_helpers::prepare_chroot_bash(rootfs);
    const fs::path probe = ALFS_ABSTRACT_SOCKET_PROBE_PATH;
    fs::create_directories(rootfs / "usr" / "bin");
    fs::copy_file(probe, rootfs / "usr" / "bin" / "abstract-socket-probe");
    test_helpers::copy_runtime_dependencies(rootfs, probe);

    const AbstractListener listener;
    require(listener.reachable_here(), "The test process should reach its own abstract socket.");
    const int abi = alfs::runner::landlock_abi_version();
    const bool scoped = abi >= alfs::runner::kAbstractSocketScopeLandlockAbi;
    std::cout << "Landlock ABI of this kernel: " << abi << '\n';
    // Under ThreadSanitizer the forked sandbox launcher's _exit() writes out the stdio
    // buffers it inherited, so nothing may be pending when a sandbox starts.
    std::cout.flush();

    struct Step
    {
        ExecContext context;
        std::string probe;
        std::string name;
    };
    const std::array<Step, 2> steps = {Step{.context = ExecContext::ChrootRoot,
                                            .probe = "/usr/bin/abstract-socket-probe",
                                            .name = "chroot"},
                                       Step{.context = ExecContext::HostCrossUser,
                                            .probe = "\"$LFS/usr/bin/abstract-socket-probe\"",
                                            .name = "host-cross"}};
    alfs::runner::NamespaceJail jail(rootfs);
    for (const Step &step : steps)
    {
        const std::string connect = step.probe + " " + listener.name();
        jail.set_network(false);
        const int offline = jail.run_in_context(step.context, connect, {}, {});
        require(offline == 1, "An offline " + step.name +
                                  " step has its own network namespace without the host's "
                                  "abstract sockets (the probe exited " +
                                  std::to_string(offline) + ").");
        jail.set_network(true);
        const int networked = jail.run_in_context(step.context, connect, {}, {});
        if (scoped)
            require(networked == 2, "A networked " + step.name +
                                        " step must not connect to the host's abstract sockets "
                                        "(the probe exited " +
                                        std::to_string(networked) + "; 0 is connected).");
        else
            require(networked == 0, "Without Landlock ABI 6 a networked " + step.name +
                                        " step reaches the host's abstract sockets, as "
                                        "SECURITY.md says (the probe exited " +
                                        std::to_string(networked) + ").");
        require(jail.run_in_context(step.context, step.probe + " --inner", {}, {}) == 0,
                "An abstract socket made inside a networked " + step.name +
                    " step must accept connections.");
    }
    jail.set_network(false);
    if (!scoped)
        alfs::test::skip_check(
            "a kernel whose Landlock scopes abstract UNIX sockets (ABI 6, Linux 6.12; this one "
            "has ABI " +
            std::to_string(abi) + ")");
}

/// @brief Compiles the dynamically linked ownership regression probe.
///
/// @param source C source file containing the ownership calls.
/// @param output Destination for the compiled probe executable.
/// @return True when the system C compiler exits successfully.
/// @throws std::runtime_error If process creation or waiting fails.
bool compile_ownership_probe(const std::filesystem::path &source,
                             const std::filesystem::path &output)
{
    const pid_t child = fork();
    if (child < 0)
        throw std::runtime_error("Unable to start the ownership regression compiler.");
    if (child == 0)
    {
        execlp("cc", "cc", "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-o", output.c_str(),
               source.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }

    int status = 0;
    while (waitpid(child, &status, 0) < 0)
    {
        if (errno != EINTR)
            throw std::runtime_error("Unable to wait for the ownership regression compiler.");
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/// @brief Verifies sandbox isolation arguments and quiet/verbose output capture.
///
/// @details Still one block of checks; it points `ALFS_BWRAP` at a shim for its last
/// checks and restores it only when they pass.
/// @throws std::runtime_error If ownership probe compilation, file setup, or a check fails.
void test_containment()
{
    namespace fs = std::filesystem;
    const auto temp_root = alfs::test::make_temp_dir("alfs-next-sandbox");
    const auto rootfs = temp_root / "rootfs";
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "sources");

    alfs::runner::NamespaceJail sandbox(rootfs);
    const int status =
        sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser,
                               "test ! -w /etc/hostname && "
                               "tmpdir=$(mktemp -d /tmp/alfs-next-sandbox.XXXXXX) && "
                               "printf temporary > \"$tmpdir/result\" && "
                               "test -f \"$tmpdir/result\" && rm \"$tmpdir/result\" && "
                               "rmdir \"$tmpdir\" && "
                               "printf isolated > \"$LFS/etc/sandbox-result\"",
                               {}, rootfs / "sources");
    require(status == 0, "HostCrossUser temporary directory setup failed.");

    std::ifstream result(rootfs / "etc" / "sandbox-result");
    std::string contents;
    result >> contents;
    require(contents == "isolated", "HostCrossUser rootfs write failed.");

    // The host's /run holds the session bus, the systemd user manager, agent
    // sockets, and container engines; connecting needs no write access to
    // the mount. Only the directories leading to the rootfs may appear.
    require(sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser,
                                   "shopt -s nullglob dotglob\n"
                                   "for entry in /run/*; do\n"
                                   "  case \"$LFS/\" in \"$entry\"/*) ;; *) exit 1 ;; esac\n"
                                   "done",
                                   {}, rootfs / "sources") == 0,
            "HostCrossUser steps must not see the host's /run.");

    // wait4() reports the largest process of the sandbox tree: here bash holding 40 MB.
    require(sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser,
                                   "x=$(head -c 40000000 /dev/zero | tr '\\0' a); "
                                   "test ${#x} -eq 40000000",
                                   {}, rootfs / "sources") == 0 &&
                sandbox.last_peak_rss_kb() >= 30000,
            "The sandbox should report the peak memory of its commands.");

    {
        // Book commands get umask 022 whatever the caller's is: a host login
        // umask of 002 must not leave the target's files group-writable.
        const mode_t caller_umask = ::umask(S_IWOTH);
        require(sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser,
                                       "test \"$(umask)\" = 0022 && "
                                       "printf x > \"$LFS/etc/umask-file\" && "
                                       "mkdir \"$LFS/etc/umask-dir\"",
                                       {}, rootfs / "sources") == 0,
                "Book commands should run with umask 022.");
        require(::umask(caller_umask) == S_IWOTH,
                "The sandbox must not change the caller's own umask.");
        const auto file_perms = fs::status(rootfs / "etc" / "umask-file").permissions();
        const auto dir_perms = fs::status(rootfs / "etc" / "umask-dir").permissions();
        constexpr auto kGroupOrOtherWrite = fs::perms::group_write | fs::perms::others_write;
        require((file_perms & kGroupOrOtherWrite) == fs::perms::none &&
                    (dir_perms & kGroupOrOtherWrite) == fs::perms::none,
                "Files created by book commands must not be group-writable.");
    }

    {
        // `--events` makes alfs-builder ignore SIGPIPE, and an ignored signal survives
        // execve. Book commands must still start with default handling and no blocked
        // signals, or `cmd | head` and SIGPIPE test suites misbehave.
        struct sigaction ignore = {};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        struct sigaction previous = {};
        require(::sigaction(SIGPIPE, &ignore, &previous) == 0, "Unable to ignore SIGPIPE.");
        const int signal_status = sandbox.run_in_context(
            alfs::core::ExecContext::HostCrossUser,
            "while read -r key value; do\n"
            "  case \"$key\" in SigIgn:) ignored=$value ;; SigBlk:) blocked=$value ;; esac\n"
            "done < /proc/self/status\n"
            "(( (16#$ignored >> (13 - 1)) & 1 )) && exit 3\n"
            "(( 16#$blocked == 0 )) || exit 4\n"
            "yes | head -n 1 >/dev/null",
            {}, rootfs / "sources");
        require(::sigaction(SIGPIPE, &previous, nullptr) == 0, "Unable to restore SIGPIPE.");
        require(signal_status == 0,
                "Sandboxed commands must start with SIGPIPE at its default and nothing blocked.");
    }

    struct StopCase
    {
        bool verbose;
        int delay_ms;
        const char *marker;
        bool chatty = false;
    };
    for (const StopCase stop_case :
         {StopCase{.verbose = false, .delay_ms = 500, .marker = "20.5171"},
          StopCase{.verbose = true, .delay_ms = 500, .marker = "20.5172"},
          StopCase{.verbose = false, .delay_ms = 0, .marker = "20.5173"},
          StopCase{.verbose = true, .delay_ms = 500, .marker = "20.5174", .chatty = true}})
    {
        // A SIGINT sent only to alfs-builder (not its process group) must still end
        // the running package instead of waiting for it to finish. A delay of 0 sends
        // it while bwrap is still starting, before its --die-with-parent is armed.
        alfs::runner::reset_build_control();
        alfs::runner::install_build_signal_handlers();
        const bool verbose = stop_case.verbose;
        const std::string marker = stop_case.marker;
        std::thread interrupter(
            [delay = stop_case.delay_ms]
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                ::kill(::getpid(), SIGINT);
            });
        const auto started = std::chrono::steady_clock::now();
        // A chatty command prints without pause, so the output pipe never idles.
        const std::string command =
            stop_case.chatty ? "exec bash -c 'while :; do echo busy sleep " + marker + "; done'"
                             : "sleep " + marker + "; exit 0";
        const int interrupted_status = sandbox.run_in_context(
            alfs::core::ExecContext::HostCrossUser, command, {}, rootfs / "sources", "",
            temp_root / "interrupted-package.log", verbose);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        interrupter.join();
        std::signal(SIGINT, SIG_DFL);
        require(alfs::runner::build_stop_requested(), "SIGINT should request a build stop.");
        alfs::runner::reset_build_control();
        require(interrupted_status != 0, "An interrupted package must not report success.");
        require(elapsed < std::chrono::seconds(10), "A stop request must end the running sandbox.");
        // bwrap's --die-with-parent takes the sandboxed commands down too.
        bool leftover = false;
        for (int attempt = 0; attempt < 50; ++attempt)
        {
            // Both the plain and the chatty command carry "sleep <marker>".
            leftover = alfs::test::process_running_with("sleep " + marker);
            if (!leftover)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        require(!leftover, "The interrupted package's commands must not keep running.");
    }

    const auto ownership_root = temp_root / "ownership-shim";
    const auto ownership_rootfs = ownership_root / "rootfs";
    test_helpers::prepare_chroot_bash(ownership_rootfs);
    const auto ownership_source = temp_root / "ownership-probe.c";
    const auto ownership_binary = ownership_rootfs / "bin" / "ownership-probe";
    {
        std::ofstream source(ownership_source);
        source << R"c(
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

int main(void)
{
    const char *path = "/ownership-target";
    const char *link_path = "/ownership-link";
    const int descriptor = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (descriptor < 0)
        return 2;
    if (symlink(path, link_path) != 0)
        return 3;

    errno = 0;
    if (chown(path, 0, 5) != 0 || errno != 0)
        return 4;
    errno = 0;
    if (fchown(descriptor, (uid_t)-1, 7) != 0 || errno != 0)
        return 5;
    errno = 0;
    if (lchown(link_path, (uid_t)-1, 5) != 0 || errno != 0)
        return 6;
    const int root_descriptor = open("/", O_RDONLY | O_DIRECTORY);
    if (root_descriptor < 0)
        return 7;
    errno = 0;
    if (fchownat(root_descriptor, "ownership-target", 9, (gid_t)-1, 0) != 0 ||
        errno != 0)
        return 8;

    close(descriptor);
    close(root_descriptor);
    return 0;
}
)c";
        source.close();
        if (!source)
            throw std::runtime_error("Unable to write the ownership regression probe.");
    }
    require(compile_ownership_probe(ownership_source, ownership_binary),
            "Unable to compile the ownership regression probe.");
    const auto ownership_log = ownership_rootfs / alfs::runner::kOwnershipMapPath;
    alfs::runner::NamespaceJail ownership_sandbox(ownership_rootfs,
                                                  alfs::runner::OwnershipRecording::Rootfs);
    const int ownership_status = ownership_sandbox.run_in_context(
        alfs::core::ExecContext::ChrootRoot, "/bin/ownership-probe", {}, {});
    require(ownership_status == 0, "ChrootRoot ownership calls to unmapped GID 5 should succeed.");

    // Like real root, ChrootRoot writes files without write permission:
    // `groupadd` rewrites /etc/gshadow, which shadow's grpconv leaves 0400.
    {
        const fs::path gshadow = ownership_rootfs / "etc" / "gshadow";
        fs::create_directories(gshadow.parent_path());
        std::ofstream(gshadow) << "root:*::\n";
        fs::permissions(gshadow, fs::perms::owner_read, fs::perm_options::replace);
        require(ownership_sandbox.run_in_context(alfs::core::ExecContext::ChrootRoot,
                                                 "printf 'ldap:!::\\n' >> /etc/gshadow && "
                                                 "test -r /etc/gshadow",
                                                 {}, {}) == 0,
                "ChrootRoot should write a read-only file like root.");
        std::ifstream written(gshadow);
        const std::string gshadow_text((std::istreambuf_iterator<char>(written)),
                                       std::istreambuf_iterator<char>());
        require(gshadow_text == "root:*::\nldap:!::\n",
                "The appended group should be in the file.");
        require(ownership_sandbox.run_in_context(alfs::core::ExecContext::ChrootUnprivileged,
                                                 "printf x >> /etc/gshadow", {}, {}) != 0,
                "The unprivileged context must stay without root's file access.");
    }
    // The recorder is preloaded from /usr/lib (host AppArmor profiles such as
    // Ubuntu's locale and hostname may not map it from /tmp) on a mount point
    // that is gone after the run, also when a crashed run left an empty one.
    {
        const fs::path mount_point = ownership_rootfs / "usr" / "lib" / ".alfs-chown-shim.so";
        fs::create_directories(mount_point.parent_path());
        {
            std::ofstream(mount_point).close();
            require(ownership_sandbox.run_in_context(
                        alfs::core::ExecContext::ChrootRoot,
                        "test \"$LD_PRELOAD\" = /usr/lib/.alfs-chown-shim.so && "
                        "test -s /usr/lib/.alfs-chown-shim.so",
                        {}, {}) == 0,
                    "The recorder should be preloaded from /usr/lib.");
            require(!fs::exists(fs::symlink_status(mount_point)),
                    "The recorder's mount point must not stay in the rootfs.");
        }
    }
    // Book commands empty /tmp (LFS's Cleaning Up page runs rm -rf /tmp/{*,.*}),
    // so no sandbox mount may be there: the step succeeds and the recorder keeps
    // writing to its log.
    {
        test_helpers::copy_host_program(ownership_rootfs, "rm");
        test_helpers::copy_host_program(ownership_rootfs, "chown");
        require(ownership_sandbox.run_in_context(alfs::core::ExecContext::ChrootRoot,
                                                 "rm -rf /tmp/{*,.*} && : > /cleanup-target && "
                                                 "chown 31:32 /cleanup-target",
                                                 {}, {}) == 0,
                "A ChrootRoot step that empties /tmp should succeed.");
        std::ifstream records(ownership_log);
        bool recorded = false;
        for (std::string line; std::getline(records, line);)
            recorded = recorded || line == "/cleanup-target\t31\t32";
        require(recorded, "The recorder should keep recording after /tmp was emptied.");
    }

    // Packages whose book needs the Internet keep the host's network and DNS
    // settings; the rootfs gets no resolv.conf from it.
    {
        const auto line_count = [](const fs::path &path)
        {
            std::ifstream input(path);
            std::size_t lines = 0;
            for (std::string line; std::getline(input, line);)
                ++lines;
            return lines;
        };
        const std::string count_devices =
            "n=0; while read -r l; do n=$((n+1)); done < /proc/net/dev; printf %s $n > /net-count";
        require(ownership_sandbox.run_in_context(alfs::core::ExecContext::ChrootRoot, count_devices,
                                                 {}, {}) == 0 &&
                    line_count(ownership_rootfs / "net-count") == 1,
                "Counting network devices should work.");
        std::ifstream isolated_count(ownership_rootfs / "net-count");
        std::size_t isolated = 0;
        isolated_count >> isolated;
        require(isolated == 3, "Without network the sandbox should only see loopback.");
        const auto isolated_args =
            ownership_sandbox.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        require(std::ranges::find(isolated_args, "--share-net") == isolated_args.end(),
                "The network stays unshared by default.");

        ownership_sandbox.set_network(true);
        const auto networked =
            ownership_sandbox.namespace_arguments(alfs::core::ExecContext::ChrootRoot);
        require(std::ranges::find(networked, "--share-net") != networked.end(),
                "A networked package keeps the host network.");
        const bool host_resolver = fs::is_regular_file("/etc/resolv.conf");
        require(ownership_sandbox.run_in_context(
                    alfs::core::ExecContext::ChrootRoot,
                    count_devices + (host_resolver ? "; while IFS= read -r l; do printf '%s\\n' "
                                                     "\"$l\"; done < /etc/resolv.conf > /dns-copy"
                                                   : ""),
                    {}, {}) == 0,
                "A networked run should start.");
        std::ifstream shared_count(ownership_rootfs / "net-count");
        std::size_t shared = 0;
        shared_count >> shared;
        require(shared == line_count("/proc/net/dev"),
                "A networked run should see the host's network devices.");
        if (host_resolver)
        {
            std::ifstream host_file("/etc/resolv.conf");
            std::ifstream copy_file(ownership_rootfs / "dns-copy");
            const std::string host_text((std::istreambuf_iterator<char>(host_file)),
                                        std::istreambuf_iterator<char>());
            const std::string copy_text((std::istreambuf_iterator<char>(copy_file)),
                                        std::istreambuf_iterator<char>());
            require(!copy_text.empty() && host_text.starts_with(copy_text.substr(0, 10)),
                    "A networked run should read the host's DNS settings.");
        }
        require(!fs::exists(fs::symlink_status(ownership_rootfs / "etc" / "resolv.conf")),
                "The temporary resolv.conf mount point must not stay in the rootfs.");
        // A resolv.conf that points at /run itself must not cover /run with a file.
        if (host_resolver)
        {
            fs::create_directories(ownership_rootfs / "etc");
            fs::create_symlink("../run", ownership_rootfs / "etc" / "resolv.conf");
            require(ownership_sandbox.run_in_context(alfs::core::ExecContext::ChrootRoot,
                                                     "test -d /run && : > /run/alfs-probe", {},
                                                     {}) == 0,
                    "/run should stay a directory when resolv.conf points at it.");
            fs::remove(ownership_rootfs / "etc" / "resolv.conf");
        }
        ownership_sandbox.set_network(false);
    }
    std::ifstream ownership_records(ownership_log);
    std::vector<std::string> ownership_lines;
    std::string ownership_line;
    while (std::getline(ownership_records, ownership_line))
        ownership_lines.push_back(ownership_line);
    require(std::count(ownership_lines.begin(), ownership_lines.end(), "/ownership-target\t0\t5") ==
                    1 &&
                std::count(ownership_lines.begin(), ownership_lines.end(),
                           "/ownership-target\t0\t7") == 1 &&
                std::count(ownership_lines.begin(), ownership_lines.end(),
                           "/ownership-target\t9\t7") == 1,
            "Ownership records should merge unchanged UID/GID components.");
    require(std::count(ownership_lines.begin(), ownership_lines.end(), "/ownership-link\t0\t5") ==
                1,
            "lchown should append a no-follow ownership record.");

    // Verify bwrap --uid / --gid arguments across execution contexts using a PATH shim
    const auto shim_dir = temp_root / "bin";
    const auto args_log = temp_root / "bwrap-args.txt";
    fs::create_directories(shim_dir);
    const auto shim_path = shim_dir / "bwrap";
    {
        std::ofstream shim(shim_path);
        shim << "#!/bin/sh\n"
             << R"(printf '%s\n' "$@" > ")" << args_log.string() << "\"\n";
    }
    fs::permissions(shim_path, fs::perms::owner_read | fs::perms::owner_write |
                                   fs::perms::owner_exec | fs::perms::group_read |
                                   fs::perms::group_exec | fs::perms::others_read |
                                   fs::perms::others_exec);

    const char *orig_path_env = std::getenv("PATH");
    const std::string orig_path = orig_path_env ? orig_path_env : "";
    const std::string test_path = shim_dir.string() + (orig_path.empty() ? "" : ":" + orig_path);
    setenv("PATH", test_path.c_str(), 1);
    // The bundled Bubblewrap would win over PATH; point the sandbox at the shim.
    setenv("ALFS_BWRAP", shim_path.c_str(), 1);

    auto capture_bwrap_args = [&](alfs::core::ExecContext ctx, const fs::path &workdir)
    {
        fs::remove(args_log);
        const int rc = sandbox.run_in_context(ctx, "true", {}, workdir);
        require(rc == 0, "the bwrap shim runs the command");
        std::vector<std::string> captured;
        std::ifstream in(args_log);
        std::string line;
        while (std::getline(in, line))
            captured.push_back(line);
        return captured;
    };

    auto has_flag_pair =
        [](const std::vector<std::string> &args, const std::string &flag, const std::string &value)
    {
        for (size_t i = 0; i + 1 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == value)
                return true;
        }
        return false;
    };

    auto find_mount = [](const std::vector<std::string> &args, const std::string &flag,
                         const std::string &source, const std::string &destination)
    {
        for (size_t i = 0; i + 2 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == source && args[i + 2] == destination)
                return i;
        }
        return args.size();
    };

    auto find_pair =
        [](const std::vector<std::string> &args, const std::string &flag, const std::string &value)
    {
        for (size_t i = 0; i + 1 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == value)
                return i;
        }
        return args.size();
    };

    const auto root_args = capture_bwrap_args(alfs::core::ExecContext::ChrootRoot, {});
    require(has_flag_pair(root_args, "--uid", "0"), "ChrootRoot runs as user 0");
    require(has_flag_pair(root_args, "--gid", "0"), "ChrootRoot runs as group 0");
    require(has_flag_pair(root_args, "--cap-add", "CAP_DAC_OVERRIDE"),
            "ChrootRoot keeps CAP_DAC_OVERRIDE");

    const auto unpriv_args = capture_bwrap_args(alfs::core::ExecContext::ChrootUnprivileged, {});
    require(has_flag_pair(unpriv_args, "--uid", "65534"), "ChrootUnprivileged runs as user 65534");
    require(has_flag_pair(unpriv_args, "--gid", "65534"), "ChrootUnprivileged runs as group 65534");
    require(std::ranges::find(unpriv_args, "--cap-add") == unpriv_args.end(),
            "ChrootUnprivileged gets no capability");

    const auto host_args = capture_bwrap_args(alfs::core::ExecContext::HostCrossUser, {});
    require(std::ranges::find(host_args, "--uid") == host_args.end(), "HostCrossUser sets no user");
    require(std::ranges::find(host_args, "--gid") == host_args.end(),
            "HostCrossUser sets no group");

    const fs::path external_workdir = temp_root / "external-workdir";
    fs::create_directories(external_workdir);
    const auto external_workdir_args =
        capture_bwrap_args(alfs::core::ExecContext::HostCrossUser, external_workdir);
    const size_t tmpfs_tmp_index = find_pair(external_workdir_args, "--tmpfs", "/tmp");
    const size_t tmpfs_shm_index = find_pair(external_workdir_args, "--tmpfs", "/dev/shm");
    const size_t tmpfs_run_index = find_pair(external_workdir_args, "--tmpfs", "/run");
    const size_t workdir_bind_index = find_mount(
        external_workdir_args, "--bind", fs::absolute(external_workdir).lexically_normal().string(),
        fs::absolute(external_workdir).lexically_normal().string());
    const size_t rootfs_bind_index =
        find_mount(external_workdir_args, "--bind", fs::absolute(rootfs).string(),
                   fs::absolute(rootfs).string());
    require(tmpfs_tmp_index < tmpfs_shm_index && tmpfs_shm_index < workdir_bind_index &&
                workdir_bind_index < rootfs_bind_index,
            "the /tmp and /dev/shm tmpfs and the outside working directory are mounted before the "
            "rootfs");
    // A rootfs or working directory below /run (a disk mounted at /run/media)
    // is bound after the empty /run, so it stays reachable.
    require(tmpfs_run_index < workdir_bind_index && tmpfs_run_index < rootfs_bind_index,
            "HostCrossUser mounts an empty /run before the working directory and the rootfs");
    const auto rootfs_workdir_args =
        capture_bwrap_args(alfs::core::ExecContext::HostCrossUser, rootfs / "sources");
    require(std::count(rootfs_workdir_args.begin(), rootfs_workdir_args.end(), "--bind") == 1,
            "a working directory inside the rootfs gets no bind of its own");

    // A tree built in RAM or on a fast disk appears at its usual sources path.
    {
        const fs::path tree_sources = temp_root / "tree-sources";
        const fs::path ram_tree = temp_root / "ram" / "pkg-1.0";
        fs::create_directories(ram_tree);
        alfs::runner::NamespaceJail tree_sandbox(rootfs, {}, tree_sources);
        tree_sandbox.set_build_tree_mount(ram_tree);
        const auto capture_tree_args = [&](alfs::core::ExecContext ctx)
        {
            fs::remove(args_log);
            require(tree_sandbox.run_in_context(ctx, "true", {}, {}) == 0,
                    "the bwrap shim runs the command with a build tree mount");
            std::vector<std::string> captured;
            std::ifstream in(args_log);
            for (std::string line; std::getline(in, line);)
                captured.push_back(line);
            return captured;
        };
        const auto chroot_args = capture_tree_args(alfs::core::ExecContext::ChrootRoot);
        const size_t sources_bind =
            find_mount(chroot_args, "--bind",
                       fs::absolute(tree_sources).lexically_normal().string(), "/sources");
        const size_t tree_bind =
            find_mount(chroot_args, "--bind", ram_tree.string(), "/sources/pkg-1.0");
        require(sources_bind < tree_bind && tree_bind < chroot_args.size(),
                "in chroot the build tree is bound after /sources");
        require(fs::is_directory(tree_sources / "pkg-1.0"),
                "the build tree gets its mount point below the sources directory");
        const auto cross_args = capture_tree_args(alfs::core::ExecContext::HostCrossUser);
        const size_t cross_tree_bind =
            find_mount(cross_args, "--bind", ram_tree.string(),
                       (fs::absolute(tree_sources).lexically_normal() / "pkg-1.0").string());
        const size_t cross_rootfs_bind = find_mount(
            cross_args, "--bind", fs::absolute(rootfs).string(), fs::absolute(rootfs).string());
        require(cross_rootfs_bind < cross_tree_bind && cross_tree_bind < cross_args.size(),
                "in host-cross the build tree is bound after the rootfs");
        tree_sandbox.set_build_tree_mount({});
        const auto plain_args = capture_tree_args(alfs::core::ExecContext::ChrootRoot);
        require(find_mount(plain_args, "--bind", ram_tree.string(), "/sources/pkg-1.0") ==
                    plain_args.size(),
                "a cleared build tree mount is not bound");
    }

    {
        std::ofstream shim(shim_path);
        shim << "#!/bin/sh\n"
             << "while [ \"$1\" != \"--\" ]; do shift; done\n"
             << "shift\n"
             << "exec \"$@\"\n";
    }
    const auto quiet_log = temp_root / "quiet-package.log";
    const int quiet_status =
        sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser,
                               "printf 'quiet stdout\\n'; printf 'quiet stderr\\n' >&2", {},
                               rootfs / "sources", "", quiet_log, false);
    require(quiet_status == 0, "a quiet command succeeds");
    std::ifstream quiet_output(quiet_log);
    const std::string quiet_contents((std::istreambuf_iterator<char>(quiet_output)),
                                     std::istreambuf_iterator<char>());
    require(quiet_contents.find("quiet stdout") != std::string::npos,
            "the package log gets the quiet command's stdout");
    require(quiet_contents.find("quiet stderr") != std::string::npos,
            "the package log gets the quiet command's stderr");

    const auto verbose_log = temp_root / "verbose-package.log";
    const int verbose_status =
        sandbox.run_in_context(alfs::core::ExecContext::HostCrossUser, "printf 'verbose output\\n'",
                               {}, rootfs / "sources", "", verbose_log, true);
    require(verbose_status == 0, "a verbose command succeeds");
    std::ifstream verbose_output(verbose_log);
    std::string verbose_contents;
    std::getline(verbose_output, verbose_contents);
    require(verbose_contents == "verbose output",
            "the package log gets the verbose command's output");

    {
        // Give the test process a stdin that never delivers data or EOF, like an idle
        // terminal. A sandboxed `read` must still end at once because it sees /dev/null.
        std::array<int, 2> idle_stdin{-1, -1};
        require(pipe(idle_stdin.data()) == 0, "Unable to create the idle stdin pipe.");
        const int saved_stdin = dup(STDIN_FILENO);
        require(saved_stdin >= 0 && dup2(idle_stdin[0], STDIN_FILENO) >= 0,
                "Unable to replace the test stdin.");
        alarm(30);
        const auto read_started = std::chrono::steady_clock::now();
        const int read_status = sandbox.run_in_context(
            alfs::core::ExecContext::HostCrossUser,
            "if read -r answer; then exit 3; fi\n"
            "if IFS= read -r -s -p 'Password: ' password; then exit 4; fi\n"
            "cat <<'ALFS_PROMPT_EOF' | { read -r fed; test \"$fed\" = heredoc; }\n"
            "heredoc\n"
            "ALFS_PROMPT_EOF\n",
            {}, rootfs / "sources", "", temp_root / "stdin-package.log", false);
        alarm(0);
        const auto read_elapsed = std::chrono::steady_clock::now() - read_started;
        dup2(saved_stdin, STDIN_FILENO);
        ::close(saved_stdin);
        ::close(idle_stdin[0]);
        ::close(idle_stdin[1]);
        require(read_status == 0, "Sandboxed read did not get EOF, or the heredoc input failed.");
        require(read_elapsed < std::chrono::seconds(10), "Sandboxed read waited for input.");
    }

    if (orig_path_env)
        setenv("PATH", orig_path.c_str(), 1);
    else
        unsetenv("PATH");
    unsetenv("ALFS_BWRAP");

    fs::remove_all(temp_root);
}
} // namespace

/// @brief Runs the sandbox cases.
///
/// @param argc Argument count.
/// @param argv Case filters (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    // Before the containment case, which may leave ALFS_BWRAP at its shim when it fails.
    cases.run("networked steps stay off the host's abstract sockets",
              test_networked_abstract_sockets);
    cases.run("containment", test_containment);
    return cases.finish();
}
