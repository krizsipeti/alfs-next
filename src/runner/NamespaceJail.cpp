#include "alfs/runner/NamespaceJail.hpp"
#include <sched.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <cstdlib>

namespace alfs::runner
{
    NamespaceJail::NamespaceJail(std::filesystem::path rootfs_dir) : rootfs_dir_(std::move(rootfs_dir)) {}

    int NamespaceJail::run_in_context(
        core::ExecContext context,
        const std::string &script,
        const std::map<std::string, std::string> &env,
        const std::filesystem::path &workdir) const
    {
        pid_t pid = fork();
        if (pid < 0)
        {
            throw std::runtime_error("fork() failed in NamespaceJail");
        }
        if (pid == 0)
        {
            if (unshare(CLONE_NEWNS | CLONE_NEWUTS) != 0)
            {
                _exit(127);
            }
            mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr);
            if (context == core::ExecContext::ChrootRoot ||
                context == core::ExecContext::ChrootUnprivileged)
            {
                if (chroot(rootfs_dir_.c_str()) != 0)
                {
                    _exit(126);
                }
                if (chdir("/") != 0)
                {
                    _exit(126);
                }
            }
            if (!workdir.empty() && std::filesystem::exists(workdir))
            {
                if (chdir(workdir.c_str()) != 0)
                {
                    _exit(125);
                }
            }
            for (const auto &[k, v] : env)
            {
                setenv(k.c_str(), v.c_str(), 1);
            }
            std::string wrapped = "set -e\n" + script;
            execl("/bin/bash", "bash", "-c", wrapped.c_str(), nullptr);
            _exit(127);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
} // namespace alfs::runner
