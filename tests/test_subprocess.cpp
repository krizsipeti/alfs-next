#include "alfs/core/Subprocess.hpp"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <unistd.h>

namespace
{
/// @brief Throws with a message when a condition does not hold.
/// @param condition Checked condition.
/// @param message Failure description.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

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
} // namespace

/// @brief Verifies the shared subprocess helper.
/// @return Zero on success.
/// @throws None (failures print and return non-zero).
int main()
{
    try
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
        require(!leaked, "descriptors without O_CLOEXEC are not inherited: " +
                             descriptors.output);
        require(descriptors.output.find("/dev/null") != std::string::npos,
                "stdin comes from /dev/null");

        // Environment overrides and the working directory.
        alfs::core::SubprocessRequest environment;
        environment.argv = {"/bin/sh", "-c", "printf '%s:%s' \"$ALFS_TEST_VALUE\" \"$PWD\""};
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

        // Captured output is capped, and the child still runs to the end.
        alfs::core::SubprocessRequest flood;
        flood.argv = {"/bin/sh", "-c", "yes | head -c 100000; exit 4"};
        flood.output_limit = 1000;
        const auto flooded = alfs::core::run_subprocess(flood);
        require(flooded.output.size() == 1000 && flooded.exit_code == 4,
                "output beyond the limit is dropped");

        // Death by a signal is 128 + the signal.
        require(shell("kill -TERM $$").exit_code == 128 + SIGTERM, "a signal gives 128 + signal");
    }
    catch (const std::exception &error)
    {
        std::cerr << "test_subprocess: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Subprocess tests passed.\n";
    return 0;
}
