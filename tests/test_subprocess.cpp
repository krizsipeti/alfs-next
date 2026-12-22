#include "alfs/core/Subprocess.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"

namespace
{
using alfs::test::require;

/// @brief Runs a shell snippet and captures its output.
/// @param script Shell code.
/// @return The result.
/// @throws std::runtime_error From run_subprocess.
alfs::core::SubprocessResult shell(const std::string &script)
{
    alfs::core::SubprocessRequest request;
    request.argv = {"/bin/sh", "-c", script};
    return alfs::core::run_subprocess(request);
}
/// @brief An inherited stdin remains in the foreground terminal's process group.
void test_inherited_terminal()
{
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    require(master >= 0, "open pseudoterminal");
    require(::grantpt(master) == 0 && ::unlockpt(master) == 0, "prepare pseudoterminal");
    const char *name = ::ptsname(master);
    require(name != nullptr, "find pseudoterminal slave");
    const std::string slave_name(name);
    const pid_t child = ::fork();
    require(child >= 0, "fork terminal session");
    if (child == 0)
    {
        if (::setsid() < 0)
            _exit(10);
        const int slave = ::open(slave_name.c_str(), O_RDWR);
        if (slave < 0 || ::ioctl(slave, TIOCSCTTY, 0) < 0 || ::dup2(slave, STDIN_FILENO) < 0)
            _exit(11);
        ::close(slave);
        alfs::core::SubprocessRequest request;
        request.argv = {"/bin/sh", "-c", "read value; printf '%s' \"$value\""};
        request.null_stdin = false;
        const auto result = alfs::core::run_subprocess(request);
        _exit(result.exit_code == 0 && result.output == "terminal-input" ? 0 : 12);
    }
    const std::string input = "terminal-input\n";
    const bool written =
        ::write(master, input.data(), input.size()) == static_cast<ssize_t>(input.size());
    int status = 0;
    pid_t waited = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((waited = ::waitpid(child, &status, WNOHANG)) == 0 &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (waited == 0)
    {
        ::kill(-child, SIGKILL);
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
    }
    ::close(master);
    require(written && waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "subprocess can read from the inherited foreground terminal");
}
/// @brief A timed command and its descendants do not outlive a caller that is killed.
///
/// @details A timed command has its own process group, which the caller's
/// signals do not reach; its guard must stop it when the caller dies, even by
/// SIGKILL.
///
/// @throws std::runtime_error If a check fails.
void test_killed_caller_leaves_no_orphan()
{
    std::array<char, 32> directory{};
    const std::string pattern = "/tmp/alfs-orphan-XXXXXX";
    std::ranges::copy(pattern, directory.begin());
    require(::mkdtemp(directory.data()) != nullptr, "create temporary directory");
    const std::filesystem::path root(directory.data());
    std::cout.flush();
    const pid_t caller = ::fork();
    require(caller >= 0, "fork the caller");
    if (caller == 0)
    {
        alfs::core::SubprocessRequest request;
        request.argv = {"/bin/sh", "-c",
                        "(sleep 2; echo survived > grandchild) & echo ready > ready; sleep 2; "
                        "echo survived > child"};
        request.working_directory = root.string();
        request.timeout = std::chrono::seconds(30);
        (void)alfs::core::run_subprocess(request);
        ::_exit(0);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(root / "ready") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool ready = std::filesystem::exists(root / "ready");
    ::kill(caller, SIGKILL);
    int status = 0;
    while (::waitpid(caller, &status, 0) < 0 && errno == EINTR)
    {
    }
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const bool child_survived = std::filesystem::exists(root / "child");
    const bool grandchild_survived = std::filesystem::exists(root / "grandchild");
    std::filesystem::remove_all(root);
    require(ready, "the timed command started");
    require(!child_survived && !grandchild_survived,
            "a timed command and its descendants stop when their caller is killed");
}

/// @brief Checks a plain run: captured output and exit status, the child's signals and
///        descriptors, its environment and working directory, and a missing program.
/// @throws std::runtime_error If a check fails.
void test_request_basics()
{
    // Output, exit status, and a program found in PATH.
    alfs::core::SubprocessRequest echo;
    echo.argv = {"sh", "-c", "printf out; printf err >&2; exit 3"};
    const auto echoed = alfs::core::run_subprocess(echo);
    require(echoed.exit_code == 3 && echoed.output == "outerr",
            "stdout and stderr are captured with the exit status");

    // A parent that ignores SIGPIPE (alfs-builder --events) does not pass
    // that on; signals the parent blocks are unblocked too.
    std::signal(SIGPIPE, SIG_IGN);
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigprocmask(SIG_BLOCK, &blocked, nullptr);
    const auto signals = shell("grep -E '^Sig(Ign|Blk):' /proc/self/status");
    require(signals.output.find("SigIgn:\t0000000000000000") != std::string::npos &&
                signals.output.find("SigBlk:\t0000000000000000") != std::string::npos,
            "the child starts with default, unblocked signals: " + signals.output);
    sigprocmask(SIG_UNBLOCK, &blocked, nullptr);
    std::signal(SIGPIPE, SIG_DFL);

    // A descriptor the parent opened without O_CLOEXEC, also one above
    // 1024, is not inherited; stdin is /dev/null.
    const int opened = ::open("/dev/null", O_RDONLY);
    const int low = ::fcntl(opened, F_DUPFD, 50);
    const int high = ::fcntl(opened, F_DUPFD, 1500);
    ::close(opened);
    const auto descriptors = shell("ls /proc/self/fd; readlink /proc/self/fd/0");
    bool leaked = false;
    for (const int descriptor : {low, high})
    {
        if (descriptor < 0)
            continue;
        leaked = leaked || descriptors.output.find("\n" + std::to_string(descriptor) + "\n") !=
                               std::string::npos;
        ::close(descriptor);
    }
    require(!leaked, "descriptors without O_CLOEXEC are not inherited: " + descriptors.output);
    require(descriptors.output.find("/dev/null") != std::string::npos,
            "stdin comes from /dev/null");

    // Environment overrides and the working directory.
    alfs::core::SubprocessRequest environment;
    environment.argv = {"/bin/sh", "-c", R"(printf '%s:%s' "$ALFS_TEST_VALUE" "$PWD")"};
    environment.environment = {"ALFS_TEST_VALUE=x y"};
    environment.working_directory = "/";
    require(alfs::core::run_subprocess(environment).output == "x y:/",
            "environment overrides and the working directory apply");

    // A missing program is a start error, not an exception.
    alfs::core::SubprocessRequest missing;
    missing.argv = {"alfs-no-such-program"};
    const auto absent = alfs::core::run_subprocess(missing);
    require(absent.exit_code == 127 && !absent.start_error.empty(),
            "a missing program reports 127 and why");
}

/// @brief Checks timeouts (also of a grandchild), the refusal of a timed run on the
///        caller's terminal, the output limit, and the status of a child killed by a signal.
/// @throws std::runtime_error If a check fails.
void test_timeouts_and_limits()
{
    alfs::core::SubprocessRequest timed_terminal;
    timed_terminal.argv = {"true"};
    timed_terminal.null_stdin = false;
    timed_terminal.timeout = std::chrono::seconds(1);
    bool rejected = false;
    try
    {
        static_cast<void>(alfs::core::run_subprocess(timed_terminal));
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    require(rejected, "a timed subprocess cannot inherit stdin");

    // A timeout kills the child, with and without captured output.
    for (const auto output :
         {alfs::core::SubprocessOutput::Capture, alfs::core::SubprocessOutput::Discard})
    {
        alfs::core::SubprocessRequest slow;
        slow.argv = {"/bin/sh", "-c", "sleep 30"};
        slow.output = output;
        slow.timeout = std::chrono::milliseconds(200);
        const auto started = std::chrono::steady_clock::now();
        const auto stopped = alfs::core::run_subprocess(slow);
        require(stopped.timed_out && stopped.exit_code == -1 &&
                    std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
                "a timeout kills the child");
    }

    // A descendant must not continue working after a timeout. In capture
    // mode the group leader exits first, leaving its grandchild holding the
    // pipe open; in discard mode the leader waits for the grandchild.
    for (const auto output :
         {alfs::core::SubprocessOutput::Capture, alfs::core::SubprocessOutput::Discard})
    {
        std::array<char, 32> directory{};
        const std::string pattern = "/tmp/alfs-subprocess-XXXXXX";
        std::ranges::copy(pattern, directory.begin());
        require(::mkdtemp(directory.data()) != nullptr, "create temporary directory");
        const std::filesystem::path root(directory.data());
        alfs::core::SubprocessRequest descendants;
        descendants.argv = {
            "/bin/sh", "-c",
            "(echo ready > ready; sleep 2; echo survived > marker) & " +
                std::string(output == alfs::core::SubprocessOutput::Capture ? "exit 0" : "wait")};
        descendants.working_directory = root.string();
        descendants.output = output;
        descendants.timeout = std::chrono::milliseconds(700);
        const auto stopped = alfs::core::run_subprocess(descendants);
        const bool ready = std::filesystem::exists(root / "ready");
        std::this_thread::sleep_for(std::chrono::seconds(3));
        const bool survived = std::filesystem::exists(root / "marker");
        std::filesystem::remove_all(root);
        require(stopped.timed_out && stopped.exit_code == -1 && ready && !survived,
                "timeout stops a running grandchild before it can work");
    }

    alfs::core::SubprocessRequest flood;
    flood.argv = {"/bin/sh", "-c", "yes | head -c 100000; exit 4"};
    flood.output_limit = 1000;
    const auto flooded = alfs::core::run_subprocess(flood);
    require(flooded.output.size() == 1000 && flooded.exit_code == 4,
            "output beyond the limit is dropped");

    // Death by a signal is 128 + the signal.
    require(shell("kill -TERM $$").exit_code == 128 + SIGTERM, "a signal gives 128 + signal");
}
} // namespace

/// @brief Verifies the shared subprocess helper.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("request_basics", test_request_basics);
    cases.run("inherited_terminal", test_inherited_terminal);
    cases.run("killed_caller_leaves_no_orphan", test_killed_caller_leaves_no_orphan);
    cases.run("timeouts_and_limits", test_timeouts_and_limits);
    return cases.finish();
}
