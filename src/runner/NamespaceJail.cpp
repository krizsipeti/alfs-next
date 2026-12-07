#include "alfs/runner/NamespaceJail.hpp"
#include <cerrno>
#include <cstdio>
#include <array>
#include <exception>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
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
    } // namespace

    /// @brief Stores the target root filesystem path used by the sandbox.
    ///
    /// @param rootfs_dir Target filesystem writable by the build.
    NamespaceJail::NamespaceJail(std::filesystem::path rootfs_dir)
        : rootfs_dir_(std::move(rootfs_dir))
    {
    }

    /// @brief Executes commands inside a Bubblewrap namespace and captures their output.
    ///
    /// HostCrossUser mode provides writable temporary filesystems at /tmp and
    /// /dev/shm while preserving writable rootfs and external work directories.
    /// The exported LFS path is normalized without a trailing separator.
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
    int NamespaceJail::run_in_context(
        core::ExecContext context,
        const std::string &script,
        const std::map<std::string, std::string> &env,
        const std::filesystem::path &workdir,
        const std::string &env_preamble,
        const std::filesystem::path &log_file,
        bool verbose) const
    {
        std::filesystem::path rootfs =
            std::filesystem::absolute(rootfs_dir_).lexically_normal();
        while (rootfs != rootfs.root_path() && rootfs.filename().empty())
        {
            rootfs = rootfs.parent_path();
        }
        std::vector<std::string> args = {
            "bwrap",
            "--unshare-all",
            "--unshare-user",
            "--disable-userns",
            "--die-with-parent",
            "--new-session",
        };
        std::filesystem::path host_workdir;

        if (context == core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--ro-bind", "/", "/"});
            args.insert(args.end(), {
                "--proc", "/proc",
                "--dev", "/dev",
                "--tmpfs", "/tmp",
                "--tmpfs", "/dev/shm"});
            if (!workdir.empty())
            {
                host_workdir =
                    std::filesystem::absolute(workdir).lexically_normal();
                const std::filesystem::path relative_workdir =
                    host_workdir.lexically_relative(rootfs);
                const bool workdir_inside_rootfs =
                    !relative_workdir.empty() &&
                    *relative_workdir.begin() != "..";
                if (!workdir_inside_rootfs)
                    args.insert(args.end(), {
                        "--bind", host_workdir.string(), host_workdir.string()});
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

            args.insert(args.end(), {"--bind", rootfs.string(), "/"});
            if (std::filesystem::exists("/sys"))
                args.insert(args.end(), {"--ro-bind", "/sys", "/sys"});
        }

        if (context != core::ExecContext::HostCrossUser)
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
        {
            std::string environment_value = value;
            if (key == "LFS")
            {
                while (environment_value.size() > 1 &&
                       environment_value.back() == '/')
                {
                    environment_value.pop_back();
                }
            }
            args.insert(args.end(), {"--setenv", key, environment_value});
        }
        if (!workdir.empty())
            args.insert(args.end(), {
                "--chdir",
                context == core::ExecContext::HostCrossUser
                    ? host_workdir.string()
                    : workdir.string()});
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

        int log_descriptor = -1;
        int output_pipe[2] = {-1, -1};
        if (!log_file.empty())
        {
            log_descriptor = ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
            if (log_descriptor < 0)
                throw std::runtime_error("Unable to open package log " + log_file.string() + ".");
            if (verbose && pipe(output_pipe) != 0)
            {
                ::close(log_descriptor);
                throw std::runtime_error("Unable to create build output pipe.");
            }
        }

        pid_t pid = fork();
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
            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (auto &arg : args)
                argv.push_back(arg.data());
            argv.push_back(nullptr);
            execvp(argv.front(), argv.data());
            std::perror("bwrap");
            _exit(127);
        }
        if (log_descriptor >= 0 && !verbose)
            ::close(log_descriptor);
        std::exception_ptr capture_failure;
        if (verbose && output_pipe[1] >= 0)
        {
            ::close(output_pipe[1]);
            std::array<char, 4096> buffer{};
            while (true)
            {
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
                const size_t byte_count = static_cast<size_t>(count);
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
        int status = 0;
        while (waitpid(pid, &status, 0) < 0)
        {
            if (errno != EINTR)
                throw std::runtime_error("waitpid() failed for build sandbox");
        }
        if (capture_failure)
            std::rethrow_exception(capture_failure);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
} // namespace alfs::runner
