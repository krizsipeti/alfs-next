#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>
#include <string>
#include <map>

namespace alfs::runner
{
    class NamespaceJail
    {
    public:
        explicit NamespaceJail(std::filesystem::path rootfs_dir);
        int run_in_context(
            core::ExecContext context,
            const std::string &script,
            const std::map<std::string, std::string> &env,
            const std::filesystem::path &workdir,
            const std::string &env_preamble = "") const;

    private:
        std::filesystem::path rootfs_dir_;
    };
} // namespace alfs::runner
