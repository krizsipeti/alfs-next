#pragma once

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <string>

#include <fcntl.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace test_helpers
{
    /// @brief Writes a complete value to a procfs control file, retrying interrupted writes.
    ///
    /// @param path Procfs control file to update.
    /// @param value Text value to write.
    /// @return True when the entire value was written successfully.
    /// @throws None.
    inline bool write_proc_control(const char *path, const std::string &value)
    {
        const int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0)
            return false;

        std::size_t written = 0;
        while (written < value.size())
        {
            const ssize_t count = write(fd, value.data() + written,
                                        value.size() - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
            {
                close(fd);
                return false;
            }
            written += static_cast<std::size_t>(count);
        }
        close(fd);
        return true;
    }

    /// @brief Checks whether an unprivileged child can install the invoking user's UID and GID maps.
    ///
    /// @return True when CLONE_NEWUSER, setgroups denial, and both procfs mappings succeed.
    /// @throws None.
    [[nodiscard]] inline bool user_namespace_mapping_available()
    {
        const uid_t host_uid = geteuid();
        const gid_t host_gid = getegid();
        const pid_t child = fork();
        if (child < 0)
            return false;
        if (child == 0)
        {
            if (unshare(CLONE_NEWUSER) != 0 ||
                !write_proc_control("/proc/self/setgroups", "deny") ||
                !write_proc_control("/proc/self/uid_map",
                                    "0 " + std::to_string(host_uid) + " 1\n") ||
                !write_proc_control("/proc/self/gid_map",
                                    "0 " + std::to_string(host_gid) + " 1\n"))
                _exit(1);
            _exit(0);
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
