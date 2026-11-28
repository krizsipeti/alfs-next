#pragma once
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include <filesystem>

namespace alfs::runner
{
    struct BuildOptions
    {
        std::filesystem::path rootfs_dir = "/mnt/lfs";
        std::filesystem::path sources_dir = "/mnt/lfs/sources";
        std::filesystem::path output_file = "./alfs-rootfs.tar.zst";
        std::filesystem::path log_dir = "./logs";
        int jobs = 4;
        bool run_tests = false;
        bool dry_run = false;
        bool resume = false;
    };

    class Executor
    {
    public:
        explicit Executor(BuildOptions opts);
        bool execute_plan(const core::BuildPlan &plan);

    private:
        BuildOptions opts_;
        NamespaceJail jail_;
    };
} // namespace alfs::runner
