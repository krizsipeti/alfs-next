#include "alfs/core/ExecContext.hpp"
#include "alfs/core/Paths.hpp"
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
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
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

/// @brief Reads the lines of a file.
/// @param path File to read.
/// @return Its lines; none for a missing file.
/// @throws std::bad_alloc If memory runs out.
std::vector<std::string> read_lines(const std::filesystem::path &path)
{
    std::vector<std::string> lines;
    std::ifstream input(path);
    for (std::string line; std::getline(input, line);)
        lines.push_back(line);
    return lines;
}

/// @brief Writes a file, creating its directory.
/// @param path File to write.
/// @param text Contents.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const std::filesystem::path &path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    require(!output.fail(), "Unable to write " + path.string() + ".");
}

/// @brief Lists a directory tree as `find <directory>` prints it, never following a link.
/// @param directory Directory to list.
/// @return @p directory and every entry below it.
/// @throws std::filesystem::filesystem_error If the tree cannot be read.
std::set<std::string> tree_entries(const std::filesystem::path &directory)
{
    std::set<std::string> entries = {directory.string()};
    for (const auto &entry : std::filesystem::recursive_directory_iterator(directory))
        entries.insert(entry.path().string());
    return entries;
}

/// @brief Returns shell commands that list a directory tree into the fake Bubblewrap's record.
/// @param directory Directory to list; its path holds no single quote.
/// @return The commands.
/// @throws std::bad_alloc If memory runs out.
std::string record_tree(const std::filesystem::path &directory)
{
    return "find '" + directory.string() + "' > \"$0.record\"";
}

/// @brief Tells whether arguments hold a sequence of values in a row.
/// @param args Arguments.
/// @param sequence Values to find.
/// @return True when @p sequence appears in @p args.
/// @throws None.
bool has_sequence(const std::vector<std::string> &args, const std::vector<std::string> &sequence)
{
    return !std::ranges::search(args, sequence).empty();
}

/// @brief What one run through the fake Bubblewrap did.
struct FakeRun
{
    /// @brief Exit status that run_in_context() returned; -1 when it threw.
    int status = -1;
    /// @brief Message of the exception run_in_context() threw; empty when it returned.
    std::string error;
    /// @brief Arguments alfs-next passed to Bubblewrap; empty when it was not started.
    std::vector<std::string> args;
    /// @brief Lines the fake Bubblewrap's commands wrote to its record file.
    std::vector<std::string> record;
};

/// @brief A fake Bubblewrap (`ALFS_BWRAP`) that records its arguments and runs commands of the
///        test instead of a sandbox, while the mount points made for the run exist.
class FakeBubblewrap
{
public:
    /// @brief Writes the fake program and points the sandbox at it.
    /// @param directory Directory for the program and its records.
    /// @throws std::runtime_error If the program cannot be written.
    explicit FakeBubblewrap(const std::filesystem::path &directory)
        : program_(directory / "bwrap")
    {
        write_text(program_, "#!/bin/sh\n"
                             "printf '%s\\n' \"$@\" > \"$0.args\"\n"
                             ". \"$0.action\"\n");
        std::filesystem::permissions(program_, std::filesystem::perms::owner_all);
        ::setenv("ALFS_BWRAP", program_.c_str(), 1);
    }

    FakeBubblewrap(const FakeBubblewrap &) = delete;
    FakeBubblewrap &operator=(const FakeBubblewrap &) = delete;
    FakeBubblewrap(FakeBubblewrap &&) = delete;
    FakeBubblewrap &operator=(FakeBubblewrap &&) = delete;

    /// @brief Stops pointing the sandbox at the fake program.
    /// @throws None.
    ~FakeBubblewrap() { ::unsetenv("ALFS_BWRAP"); }

    /// @brief Runs `true` in a context; the fake Bubblewrap runs @p action instead.
    /// @param jail Sandbox under test.
    /// @param context Execution context.
    /// @param action Shell commands for the fake; they may write `"$0.record"`.
    /// @return What the run did.
    /// @throws std::runtime_error If the commands cannot be written.
    [[nodiscard]] FakeRun run(const alfs::runner::NamespaceJail &jail,
                              alfs::core::ExecContext context,
                              const std::string &action = ":") const
    {
        const std::string program = program_.string();
        write_text(program + ".action", action + "\n");
        std::filesystem::remove(program + ".args");
        std::filesystem::remove(program + ".record");
        FakeRun result;
        try
        {
            result.status = jail.run_in_context(context, "true", {}, {});
        }
        catch (const std::runtime_error &error)
        {
            result.error = error.what();
        }
        result.args = read_lines(program + ".args");
        result.record = read_lines(program + ".record");
        return result;
    }

private:
    /// @brief The fake Bubblewrap.
    std::filesystem::path program_;
};

/// @brief A rootfs, a host directory outside it that planted links point at, and a fake
///        Bubblewrap.
struct LinkFixture
{
    /// @brief Test directory.
    alfs::test::TempDir temp{"alfs-next-mount-links"};
    /// @brief Rootfs of the jails.
    std::filesystem::path rootfs = temp / "rootfs";
    /// @brief Host directory behind the planted links; nothing in it may change.
    std::filesystem::path host = temp / "host";
    /// @brief The fake Bubblewrap.
    FakeBubblewrap bwrap{temp / "bin"};
};

/// @brief Lists the entries of one tree listing that another lacks.
/// @param entries Listing to search.
/// @param others Listing to compare with.
/// @return The entries, each after a space; empty when there are none.
/// @throws std::bad_alloc If memory runs out.
std::string entries_missing_from(const std::set<std::string> &entries,
                                 const std::set<std::string> &others)
{
    std::string text;
    for (const std::string &entry : entries)
    {
        if (!others.contains(entry))
            text += " " + entry;
    }
    return text;
}

/// @brief Checks that nothing behind a planted link changed, neither while the run's mount
///        points existed nor afterwards.
/// @param run The run; when the fake Bubblewrap ran, its record lists the host directory.
/// @param host Host directory the link points at.
/// @param before Listing of @p host before the run.
/// @param link The planted link, for the messages.
/// @throws std::runtime_error If something changed.
void require_host_unchanged(const FakeRun &run, const std::filesystem::path &host,
                            const std::set<std::string> &before, const std::filesystem::path &link)
{
    if (!run.args.empty())
    {
        const std::set<std::string> during(run.record.begin(), run.record.end());
        require(during == before,
                "Nothing may be made behind the link " + link.string() +
                    " while the sandbox runs; new:" + entries_missing_from(during, before));
    }
    const std::set<std::string> after = tree_entries(host);
    require(after == before, "Nothing behind the link " + link.string() +
                                 " may change; new:" + entries_missing_from(after, before) +
                                 ", gone:" + entries_missing_from(before, after));
}

/// @brief Checks that a run was refused because of a symbolic link, and that the message names it.
/// @param run The run.
/// @param link The planted link.
/// @throws std::runtime_error If the run was not refused that way.
void require_refused(const FakeRun &run, const std::filesystem::path &link)
{
    const std::string name = alfs::core::normal_path(link).string();
    require(run.error.find(name + " is a symbolic link") != std::string::npos,
            "A run must be refused, naming the link " + name + "; it " +
                (run.error.empty() ? std::string("started") : "failed with: " + run.error));
}

/// @brief Refuses a symbolic link in place of a directory that chroot runs mount on.
///
/// @details Build steps run as root in the rootfs and can put a link to a host directory in
/// place of `/dev` (or `/proc`, `/tmp`, ...). Making `dev/shm` through it would create a
/// directory on the host, and bwrap would mount over whatever the link names.
/// @throws std::runtime_error If a check fails.
void test_chroot_mount_point_links()
{
    namespace fs = std::filesystem;
    const LinkFixture fixture;
    fs::create_directories(fixture.host / "kept");
    const std::set<std::string> before = tree_entries(fixture.host);
    std::vector<std::string> places = {"dev", "dev/shm", "proc", "tmp", "run"};
    if (fs::exists("/sys"))
        places.emplace_back("sys");
    for (const std::string &place : places)
    {
        fs::remove_all(fixture.rootfs);
        fs::create_directories((fixture.rootfs / place).parent_path());
        fs::create_directory_symlink(fixture.host, fixture.rootfs / place);
        const alfs::runner::NamespaceJail jail(fixture.rootfs);
        const FakeRun run =
            fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot, record_tree(fixture.host));
        require_host_unchanged(run, fixture.host, before, fixture.rootfs / place);
        require_refused(run, fixture.rootfs / place);
    }
}

/// @brief Refuses a symbolic link on the way to a build tree's mount point or to the sources
///        directory bound at `/sources`.
///
/// @details A sources directory inside the rootfs is a directory build steps can replace; a
/// link in its place would get the mount point of a tree kept in RAM made on the host, and
/// bwrap would bind whatever it names. In a sources directory outside the rootfs, which the
/// steps write too, the tree's own mount point is refused the same way.
/// @throws std::runtime_error If a check fails.
void test_sources_mount_point_links()
{
    namespace fs = std::filesystem;
    using alfs::core::ExecContext;
    const LinkFixture fixture;
    const fs::path tree = fixture.temp / "ram" / "pkg-1.0";
    fs::create_directories(tree);
    fs::create_directories(fixture.host / "kept");
    const std::set<std::string> before = tree_entries(fixture.host);
    fs::create_directories(fixture.rootfs);
    const fs::path link = fixture.rootfs / "sources";
    fs::create_directory_symlink(fixture.host, link);

    alfs::runner::NamespaceJail tree_jail(fixture.rootfs, {}, link);
    tree_jail.set_build_tree_mount(tree);
    for (const ExecContext context : {ExecContext::ChrootRoot, ExecContext::HostCrossUser})
    {
        const FakeRun run = fixture.bwrap.run(tree_jail, context, record_tree(fixture.host));
        require_host_unchanged(run, fixture.host, before, link);
        require_refused(run, link);
    }

    // With overlays the sources directory is bound at /sources by its host path.
    alfs::runner::NamespaceJail overlay_jail(fixture.rootfs, {}, link);
    overlay_jail.set_overlay_mounts({alfs::runner::OverlayMount{.lower = fixture.rootfs,
                                                                .upper = fixture.temp / "upper",
                                                                .work = fixture.temp / "work",
                                                                .destination = "/"}});
    const FakeRun overlay =
        fixture.bwrap.run(overlay_jail, ExecContext::ChrootRoot, record_tree(fixture.host));
    require_host_unchanged(overlay, fixture.host, before, link);
    require_refused(overlay, link);

    const fs::path outside = fixture.temp / "sources";
    fs::create_directories(outside);
    fs::create_directory_symlink(fixture.host, outside / "pkg-1.0");
    alfs::runner::NamespaceJail outside_jail(fixture.rootfs, {}, outside);
    outside_jail.set_build_tree_mount(tree);
    const FakeRun outside_run =
        fixture.bwrap.run(outside_jail, ExecContext::ChrootRoot, record_tree(fixture.host));
    require_host_unchanged(outside_run, fixture.host, before, outside / "pkg-1.0");
    require_refused(outside_run, outside / "pkg-1.0");
}

/// @brief Returns the host's resolver file, which networked chroot runs bind.
/// @return Its canonical path, or an empty path (after a `[SKIP]`) when the host has none.
/// @throws std::runtime_error Under `ALFS_TEST_REQUIRE_ALL` when the host has none.
std::filesystem::path host_resolver_or_skip()
{
    std::error_code error;
    std::filesystem::path host = std::filesystem::canonical("/etc/resolv.conf", error);
    if (!error && std::filesystem::is_regular_file(host, error))
        return host;
    alfs::test::skip_check("a host /etc/resolv.conf, which networked chroot runs bind");
    return {};
}

/// @brief Refuses a symbolic link in place of `/etc` on the way to the resolver's mount point.
///
/// @details A networked chroot run gets the host's `/etc/resolv.conf` bound over an empty mount
/// point when the target has none. Made through a link in place of `/etc`, the mount point
/// would be an empty file in the host directory during the run.
/// @throws std::runtime_error If a check fails.
void test_resolver_mount_point_link()
{
    namespace fs = std::filesystem;
    if (host_resolver_or_skip().empty())
        return;
    const LinkFixture fixture;
    fs::create_directories(fixture.host / "kept");
    const std::set<std::string> before = tree_entries(fixture.host);
    fs::create_directories(fixture.rootfs);
    fs::create_directory_symlink(fixture.host, fixture.rootfs / "etc");
    alfs::runner::NamespaceJail jail(fixture.rootfs);
    jail.set_network(true);
    const FakeRun run =
        fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot, record_tree(fixture.host));
    require_host_unchanged(run, fixture.host, before, fixture.rootfs / "etc");
    require_refused(run, fixture.rootfs / "etc");
}

/// @brief Looks up the target of a `resolv.conf` link inside the rootfs, as the chroot sees it.
///
/// @details A link to a file outside `/run` gets the host's settings bound over it only when
/// its target exists. A host file behind a link that a build step put on the way to the target
/// does not count.
/// @throws std::runtime_error If a check fails.
void test_resolver_link_target_in_root()
{
    namespace fs = std::filesystem;
    const fs::path host_resolver = host_resolver_or_skip();
    if (host_resolver.empty())
        return;
    const LinkFixture fixture;
    write_text(fixture.host / "resolver" / "resolv.conf", "nameserver 192.0.2.1\n");
    fs::create_directories(fixture.rootfs / "etc");
    fs::create_symlink("../var/resolver/resolv.conf", fixture.rootfs / "etc" / "resolv.conf");
    fs::create_directory_symlink(fixture.host, fixture.rootfs / "var");
    alfs::runner::NamespaceJail jail(fixture.rootfs);
    jail.set_network(true);
    const std::vector<std::string> bind = {"--ro-bind", host_resolver.string(), "/etc/resolv.conf"};
    const FakeRun through_link = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(through_link.status == 0 && !has_sequence(through_link.args, bind),
            "A host file behind the link " + (fixture.rootfs / "var").string() +
                " is not the target of resolv.conf: " + through_link.error);

    fs::remove(fixture.rootfs / "var");
    write_text(fixture.rootfs / "var" / "resolver" / "resolv.conf", "nameserver 192.0.2.2\n");
    const FakeRun inside = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(inside.status == 0 && has_sequence(inside.args, bind),
            "A resolv.conf link to a file in the rootfs gets the host's settings bound over "
            "it: " +
                inside.error);
}

/// @brief Writes a shell and a dynamic loader: the jail preloads libraries only into such a
///        chroot.
/// @param rootfs Rootfs to prepare.
/// @throws std::runtime_error If a file cannot be written.
void write_preload_chroot(const std::filesystem::path &rootfs)
{
    write_text(rootfs / "bin" / "sh", "");
    write_text(rootfs / "lib" / "ld-linux.so.2", "");
}

/// @brief Binds the ownership recorder in the chroot's `/tmp` when a symbolic link is in place
///        of `/usr` or `/usr/lib`, so no mount point is made behind it.
/// @throws std::runtime_error If a check fails.
void test_preload_mount_point_links()
{
    namespace fs = std::filesystem;
    const fs::path recorder = alfs::runner::ownership_recorder_path();
    require(!recorder.empty(), "The test needs the built ownership recorder.");
    const LinkFixture fixture;
    write_preload_chroot(fixture.rootfs);
    fs::create_directories(fixture.host / "lib");
    const std::set<std::string> before = tree_entries(fixture.host);
    const alfs::runner::NamespaceJail jail(fixture.rootfs,
                                           alfs::runner::OwnershipRecording::Rootfs);
    const std::vector<std::pair<std::string, fs::path>> links = {{"usr", fixture.host},
                                                                 {"usr/lib", fixture.host / "lib"}};
    for (const auto &[place, target] : links)
    {
        fs::remove_all(fixture.rootfs / "usr");
        fs::create_directories((fixture.rootfs / place).parent_path());
        fs::create_directory_symlink(target, fixture.rootfs / place);
        const FakeRun run =
            fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot, record_tree(fixture.host));
        require(run.status == 0,
                "A run with a link in place of /" + place + " should start: " + run.error);
        require_host_unchanged(run, fixture.host, before, fixture.rootfs / place);
        require(
            has_sequence(run.args, {"--ro-bind", recorder.string(), "/tmp/.alfs-chown-shim.so"}),
            "With a link in place of /" + place + " the recorder is bound in /tmp.");
    }
}

/// @brief Tells whether a run binds the ownership recorder into the chroot, which it does only
///        when the preload check found a shell and a dynamic loader there.
/// @param run The run.
/// @param recorder The built ownership recorder.
/// @return True when the recorder is among the arguments.
/// @throws None.
bool binds_recorder(const FakeRun &run, const std::filesystem::path &recorder)
{
    return std::ranges::find(run.args, recorder.string()) != run.args.end();
}

/// @brief Returns an absolute path that names nothing on the host, for a link whose target
///        exists only inside the rootfs.
/// @param fixture The fixture; its unique directory name makes the path unique.
/// @param name File name.
/// @return `/<the fixture's directory name>/<name>`.
/// @throws std::bad_alloc If memory runs out.
std::filesystem::path only_in_rootfs(const LinkFixture &fixture, std::string_view name)
{
    return std::filesystem::path("/") / fixture.temp.path().filename() / name;
}

/// @brief Looks for the chroot's shell inside the rootfs: a link that a build step put in place
///        of `/bin`, to a host directory holding a shell, gives the chroot no shell, while a
///        shell that is an absolute link resolving inside the rootfs counts.
/// @throws std::runtime_error If a check fails.
void test_preload_shell_in_rootfs()
{
    namespace fs = std::filesystem;
    const fs::path recorder = alfs::runner::ownership_recorder_path();
    require(!recorder.empty(), "The test needs the built ownership recorder.");
    const LinkFixture fixture;
    write_text(fixture.host / "sh", "");
    write_text(fixture.rootfs / "lib" / "ld-linux.so.2", "");
    fs::create_directory_symlink(fixture.host, fixture.rootfs / "bin");
    const alfs::runner::NamespaceJail jail(fixture.rootfs,
                                           alfs::runner::OwnershipRecording::Rootfs);
    const FakeRun planted = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(planted.status == 0,
            "A run with a link in place of /bin should start: " + planted.error);
    require(!binds_recorder(planted, recorder),
            "A shell behind a link to a host directory is not the chroot's shell.");

    fs::remove(fixture.rootfs / "bin");
    const fs::path shell = only_in_rootfs(fixture, "bash");
    write_text(fixture.rootfs / shell.relative_path(), "");
    fs::create_directories(fixture.rootfs / "bin");
    fs::create_symlink(shell, fixture.rootfs / "bin" / "sh");
    const FakeRun linked = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(linked.status == 0 && binds_recorder(linked, recorder),
            "A shell that is an absolute link inside the rootfs is the chroot's shell: " +
                linked.error);
}

/// @brief Looks for the chroot's dynamic loader inside the rootfs: a link that a build step put
///        in place of `/lib`, to a host directory holding a loader, gives the chroot no loader,
///        while a loader that is an absolute link resolving only inside the rootfs counts.
///
/// @details musl installs its loader as such a link (`/lib/ld-musl-x86_64.so.1` to
/// `/usr/lib/libc.so`), which, followed from the host, names the host's file.
/// @throws std::runtime_error If a check fails.
void test_preload_loader_in_rootfs()
{
    namespace fs = std::filesystem;
    const fs::path recorder = alfs::runner::ownership_recorder_path();
    require(!recorder.empty(), "The test needs the built ownership recorder.");
    const LinkFixture fixture;
    write_text(fixture.rootfs / "bin" / "sh", "");
    write_text(fixture.host / "ld-linux.so.2", "");
    fs::create_directory_symlink(fixture.host, fixture.rootfs / "lib");
    const alfs::runner::NamespaceJail jail(fixture.rootfs,
                                           alfs::runner::OwnershipRecording::Rootfs);
    const FakeRun planted = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(planted.status == 0,
            "A run with a link in place of /lib should start: " + planted.error);
    require(!binds_recorder(planted, recorder),
            "A loader behind a link to a host directory is not the chroot's loader.");

    fs::remove(fixture.rootfs / "lib");
    const fs::path library = only_in_rootfs(fixture, "libc.so");
    write_text(fixture.rootfs / library.relative_path(), "");
    fs::create_directories(fixture.rootfs / "lib");
    fs::create_symlink(library, fixture.rootfs / "lib" / "ld-musl-x86_64.so.1");
    const FakeRun linked = fixture.bwrap.run(jail, alfs::core::ExecContext::ChrootRoot);
    require(linked.status == 0 && binds_recorder(linked, recorder),
            "A loader that is an absolute link inside the rootfs is the chroot's loader: " +
                linked.error);
}

/// @brief Removes a mount point file from the directory it was made in, even when a build step
///        put a link to a host directory in that directory's place during the run.
///
/// @details The host directory holds empty files with the mount points' names, which a removal
/// through the link would take.
/// @throws std::runtime_error If a check fails.
void test_mount_point_removal_after_swap()
{
    namespace fs = std::filesystem;
    using alfs::core::ExecContext;
    const fs::path recorder = alfs::runner::ownership_recorder_path();
    require(!recorder.empty(), "The test needs the built ownership recorder.");
    const LinkFixture fixture;
    write_text(fixture.host / ".alfs-chown-shim.so", "");
    write_text(fixture.host / "resolv.conf", "");
    const auto swap = [&fixture](const fs::path &directory)
    {
        const std::string path = directory.string();
        return "mv '" + path + "' '" + path + ".moved' && ln -s '" + fixture.host.string() + "' '" +
               path + "'";
    };

    write_preload_chroot(fixture.rootfs);
    fs::create_directories(fixture.rootfs / "usr" / "lib");
    const alfs::runner::NamespaceJail recording(fixture.rootfs,
                                                alfs::runner::OwnershipRecording::Rootfs);
    const FakeRun preload =
        fixture.bwrap.run(recording, ExecContext::ChrootRoot, swap(fixture.rootfs / "usr" / "lib"));
    require(preload.status == 0 && has_sequence(preload.args, {"--ro-bind", recorder.string(),
                                                               "/usr/lib/.alfs-chown-shim.so"}),
            "The recorder should be bound in /usr/lib: " + preload.error);
    require(fs::exists(fixture.host / ".alfs-chown-shim.so"),
            "The recorder's mount point must not be removed through the link a step put in "
            "place of /usr/lib.");
    require(!fs::exists(
                fs::symlink_status(fixture.rootfs / "usr" / "lib.moved" / ".alfs-chown-shim.so")),
            "The recorder's mount point is removed from the directory it was made in.");

    const fs::path host_resolver = host_resolver_or_skip();
    if (host_resolver.empty())
        return;
    fs::create_directories(fixture.rootfs / "etc");
    alfs::runner::NamespaceJail networked(fixture.rootfs);
    networked.set_network(true);
    const FakeRun resolver =
        fixture.bwrap.run(networked, ExecContext::ChrootRoot, swap(fixture.rootfs / "etc"));
    require(
        resolver.status == 0 &&
            has_sequence(resolver.args, {"--ro-bind", host_resolver.string(), "/etc/resolv.conf"}),
        "The host's resolver settings should be bound at /etc/resolv.conf: " + resolver.error);
    require(fs::exists(fixture.host / "resolv.conf"),
            "The resolver's mount point must not be removed through the link a step put in "
            "place of /etc.");
    require(!fs::exists(fs::symlink_status(fixture.rootfs / "etc.moved" / "resolv.conf")),
            "The resolver's mount point is removed from the directory it was made in.");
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
    cases.run("a link in place of a chroot mount point is refused", test_chroot_mount_point_links);
    cases.run("a link on the way to a sources mount point is refused",
              test_sources_mount_point_links);
    cases.run("a link in place of /etc keeps the resolver mount point off the host",
              test_resolver_mount_point_link);
    cases.run("a resolv.conf link's target is looked up inside the rootfs",
              test_resolver_link_target_in_root);
    cases.run("a link in place of /usr keeps the recorder's mount point off the host",
              test_preload_mount_point_links);
    cases.run("the preload check looks for the shell inside the rootfs",
              test_preload_shell_in_rootfs);
    cases.run("the preload check looks for the loader inside the rootfs",
              test_preload_loader_in_rootfs);
    cases.run("mount points are removed from the directory they were made in",
              test_mount_point_removal_after_swap);
    cases.run("containment", test_containment);
    return cases.finish();
}
