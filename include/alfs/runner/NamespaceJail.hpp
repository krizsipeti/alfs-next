#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>
#include <string>
#include <map>

namespace alfs::runner
{
    /// @brief Runs build commands inside isolated Bubblewrap namespaces.
    class NamespaceJail
    {
    public:
        /// @brief Creates a sandbox for the target root filesystem.
        ///
        /// @param rootfs_dir Target filesystem writable by the build.
        explicit NamespaceJail(std::filesystem::path rootfs_dir);

        /// @brief Runs a command sequence in a Bubblewrap-isolated execution context.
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
        int run_in_context(
            core::ExecContext context,
            const std::string &script,
            const std::map<std::string, std::string> &env,
            const std::filesystem::path &workdir,
            const std::string &env_preamble = "",
            const std::filesystem::path &log_file = {},
            bool verbose = false) const;

    private:
        std::filesystem::path rootfs_dir_;
    };
} // namespace alfs::runner
