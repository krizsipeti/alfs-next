#pragma once

#include <cerrno>
#include <filesystem>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace test_helpers
{
    /// @brief Checks whether bwrap can provide a host view with a mapped root user.
    ///
    /// Probes `bwrap --unshare-user --uid 0 --gid 0 --ro-bind / / --proc /proc --dev /dev -- /bin/true`
    /// in a forked child so tests detect the same fallback path used by `PackageManifest`, including
    /// hosts where `kernel.apparmor_restrict_unprivileged_userns=1` restricts the test binary but not
    /// the AppArmor-profiled `/usr/bin/bwrap`.
    ///
    /// @return True when bwrap is installed and the probe exits with status 0.
    /// @throws None.
    [[nodiscard]] inline bool user_namespace_mapping_available()
    {
        const pid_t child = fork();
        if (child < 0)
            return false;
        if (child == 0)
        {
            const int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (null_fd >= 0)
            {
                dup2(null_fd, STDERR_FILENO);
                if (null_fd != STDERR_FILENO)
                    close(null_fd);
            }

            char bwrap[] = "bwrap";
            char unshare_user[] = "--unshare-user";
            char uid[] = "--uid";
            char uid_value[] = "0";
            char gid[] = "--gid";
            char gid_value[] = "0";
            char ro_bind[] = "--ro-bind";
            char root[] = "/";
            char proc[] = "--proc";
            char proc_path[] = "/proc";
            char dev[] = "--dev";
            char dev_path[] = "/dev";
            char separator[] = "--";
            char true_path[] = "/bin/true";
            char *argv[] = {bwrap, unshare_user, uid, uid_value, gid, gid_value,
                            ro_bind, root, root, proc, proc_path, dev, dev_path,
                            separator, true_path, nullptr};
            execvp(argv[0], argv);
            _exit(127);
        }

        int status = 0;
        while (waitpid(child, &status, 0) < 0)
        {
            if (errno != EINTR)
                return false;
        }
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }

    /// @brief Reports whether the host process can open a file directly for reading.
    ///
    /// @param file_path Path to the file being checked.
    /// @return True when a direct read-only open succeeds.
    /// @throws None.
    [[nodiscard]] inline bool host_can_read(const std::filesystem::path &file_path)
    {
        const int fd = open(file_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return false;
        close(fd);
        return true;
    }
} // namespace test_helpers
