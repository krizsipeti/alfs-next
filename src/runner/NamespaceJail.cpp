#include "alfs/runner/NamespaceJail.hpp"
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    /// @brief A sandbox számára eltárolja a cél rootfs útvonalát.
    ///
    /// @param rootfs_dir A build írásra kijelölt célfájlrendszere.
    NamespaceJail::NamespaceJail(std::filesystem::path rootfs_dir) : rootfs_dir_(std::move(rootfs_dir)) {}

    /// @brief Bubblewrap névtérben végrehajtja a megadott parancssorozatot.
    ///
    /// HostCrossUser módban a host /tmp változatlanul, csak olvashatóan marad elérhető,
    /// ezért a teszt- és buildkönyvtárak /tmp alatti munkakönyvtárként is használhatók.
    ///
    /// @param context A kiválasztott végrehajtási környezet.
    /// @param script A futtatandó bash parancssorozat.
    /// @param env A futtatási környezet változói.
    /// @param workdir A sandboxon belüli munkakönyvtár.
    /// @param env_preamble HostCrossUser esetén futtatandó környezeti előkészítés.
    /// @return A folyamat kilépési kódja, vagy -1 nem normál kilépéskor.
    /// @throws std::runtime_error Ha a fork() vagy waitpid() hívás sikertelen.
    int NamespaceJail::run_in_context(
        core::ExecContext context,
        const std::string &script,
        const std::map<std::string, std::string> &env,
        const std::filesystem::path &workdir,
        const std::string &env_preamble) const
    {
        const auto rootfs = std::filesystem::absolute(rootfs_dir_).lexically_normal();
        std::vector<std::string> args = {
            "bwrap",
            "--unshare-all",
            "--unshare-user",
            "--disable-userns",
            "--die-with-parent",
            "--new-session",
        };

        if (context == core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--ro-bind", "/", "/"});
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

            args.insert(args.end(), {"--bind", rootfs.string(), "/"});
            if (std::filesystem::exists("/sys"))
                args.insert(args.end(), {"--ro-bind", "/sys", "/sys"});
        }

        if (context == core::ExecContext::HostCrossUser)
            args.insert(args.end(), {"--proc", "/proc", "--dev", "/dev"});
        else
            args.insert(args.end(), {"--proc", "/proc", "--dev", "/dev",
                                     "--tmpfs", "/tmp", "--tmpfs", "/run",
                                     "--tmpfs", "/dev/shm"});

        args.insert(args.end(), {"--clearenv"});
        if (context == core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--setenv", "PATH", "/usr/bin:/usr/sbin:/bin:/sbin"});
            args.insert(args.end(), {"--setenv", "HOME", "/root"});
            args.insert(args.end(), {"--setenv", "LFS", rootfs.string()});
        }
        else
        {
            args.insert(args.end(), {
                "--setenv", "PATH",
                "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                "--setenv", "HOME", "/root",
                "--setenv", "TERM", "xterm-256color",
                "--setenv", "PS1", "(lfs chroot) \\u:\\w\\$ "});
        }
        for (const auto &[key, value] : env)
            args.insert(args.end(), {"--setenv", key, value});
        if (!workdir.empty())
            args.insert(args.end(), {"--chdir", workdir.string()});
        if (context == core::ExecContext::ChrootRoot)
            args.insert(args.end(), {"--uid", "0", "--gid", "0"});
        else if (context == core::ExecContext::ChrootUnprivileged)
            args.insert(args.end(), {"--uid", "65534", "--gid", "65534"});
        std::string command = "set -e\n";
        if (context == core::ExecContext::ChrootRoot ||
            context == core::ExecContext::ChrootUnprivileged)
        {
            command +=
                "if [ -d /etc/profile.d ]; then\n"
                "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                "    if [ -r \"$_alfs_profile\" ]; then\n"
                "      . \"$_alfs_profile\" || true\n"
                "    fi\n"
                "  done\n"
                "  unset _alfs_profile\n"
                "fi\n"
                "set -e\n";
        }
        if (context == core::ExecContext::HostCrossUser && !env_preamble.empty())
            command += "export LFS\n" + env_preamble + "\n";
        command += script;
        args.insert(args.end(), {"--", "/bin/bash", "--noprofile", "--norc", "-c",
                                 std::move(command)});

        pid_t pid = fork();
        if (pid < 0)
        {
            throw std::runtime_error("fork() failed in build sandbox");
        }
        if (pid == 0)
        {
            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (auto &arg : args)
                argv.push_back(arg.data());
            argv.push_back(nullptr);
            execvp(argv.front(), argv.data());
            std::perror("bwrap");
            _exit(127);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0)
        {
            if (errno != EINTR)
                throw std::runtime_error("waitpid() failed for build sandbox");
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
} // namespace alfs::runner
