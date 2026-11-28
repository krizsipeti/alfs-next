#include "alfs/runner/Executor.hpp"
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        int run_command(const std::vector<std::string> &args)
        {
            pid_t pid = fork();
            if (pid < 0)
                throw std::runtime_error("Unable to start artifact exporter.");
            if (pid == 0)
            {
                std::vector<char *> argv;
                argv.reserve(args.size() + 1);
                for (const auto &arg : args)
                    argv.push_back(const_cast<char *>(arg.c_str()));
                argv.push_back(nullptr);
                execvp(argv.front(), argv.data());
                std::perror("tar");
                _exit(127);
            }

            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error("Unable to wait for artifact exporter.");
            }
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        }

        void export_rootfs(const core::BuildPlan &plan,
                           const std::filesystem::path &rootfs,
                           const std::filesystem::path &output_file)
        {
            namespace fs = std::filesystem;
            fs::create_directories(output_file.parent_path());
            const fs::path canonical_rootfs = fs::weakly_canonical(rootfs);
            const fs::path canonical_output = fs::weakly_canonical(output_file);
            const fs::path relative_output = canonical_output.lexically_relative(canonical_rootfs);
            if (relative_output.empty() || *relative_output.begin() != "..")
                throw std::runtime_error("Artifact output must be outside the target root filesystem.");

            const fs::path staging_dir =
                output_file.parent_path() /
                (".alfs-output-" + std::to_string(static_cast<long long>(getpid())));
            if (fs::exists(staging_dir))
                throw std::runtime_error("Temporary output path already exists: " + staging_dir.string());
            if (mkdir(staging_dir.c_str(), S_IRWXU) != 0)
                throw std::runtime_error("Unable to create temporary output directory: " +
                                         std::string(std::strerror(errno)));
            const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
            const nlohmann::json metadata = {
                {"schema_version", plan.schema_version},
                {"distribution", plan.distro_name},
                {"profile", plan.profile},
                {"target_arch", plan.target_arch},
                {"book_revisions", plan.book_revisions}};
            std::ofstream metadata_file(metadata_path);
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Unable to create build metadata for the artifact.");
            }
            metadata_file << metadata.dump(2) << '\n';
            metadata_file.close();
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Failed while writing build metadata for the artifact.");
            }

            const fs::path temporary_file = staging_dir / "rootfs.tar.zst";

            const int rc = run_command({
                "tar", "--zstd", "--numeric-owner", "--xattrs", "--acls",
                "--exclude=./sources", "-cpf", temporary_file.string(),
                "-C", rootfs.string(), ".",
                "-C", staging_dir.string(), "ALFS-BUILD.json"});
            if (rc != 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Failed to create root filesystem archive (tar exit code " +
                                         std::to_string(rc) + ").");
            }
            if (!fs::is_regular_file(temporary_file) || fs::file_size(temporary_file) == 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Root filesystem archive was not created correctly.");
            }
            std::error_code ec;
            fs::rename(temporary_file, output_file, ec);
            if (ec)
            {
                std::error_code cleanup_error;
                fs::remove_all(staging_dir, cleanup_error);
                throw std::runtime_error("Unable to move completed archive into place: " + ec.message());
            }
            fs::remove_all(staging_dir, ec);
            if (ec)
                throw std::runtime_error("Archive was created, but temporary output cleanup failed: " +
                                         ec.message());
        }
    } // namespace

    Executor::Executor(BuildOptions opts)
        : opts_(std::move(opts)), jail_(opts_.rootfs_dir)
    {
        opts_.rootfs_dir = std::filesystem::absolute(opts_.rootfs_dir).lexically_normal();
        if (opts_.sources_dir == std::filesystem::path("/mnt/lfs/sources") &&
            opts_.rootfs_dir != std::filesystem::path("/mnt/lfs"))
        {
            opts_.sources_dir = opts_.rootfs_dir / "sources";
        }
        opts_.sources_dir = std::filesystem::absolute(opts_.sources_dir).lexically_normal();
        opts_.output_file = std::filesystem::absolute(opts_.output_file).lexically_normal();
    }

    bool Executor::execute_plan(const core::BuildPlan &plan)
    {
        if (!opts_.dry_run)
        {
            std::filesystem::create_directories(opts_.rootfs_dir);
            std::filesystem::create_directories(opts_.sources_dir);
            std::filesystem::create_directories(opts_.log_dir);
        }
        for (const auto &node_id : plan.execution_order)
        {
            const auto &node = plan.nodes.at(node_id);
            std::cout << "[BUILD] " << node.node_id << " (" << node.name << ")\n";
            if (opts_.dry_run)
            {
                for (const auto &step : node.steps)
                {
                    for (const auto &cmd : step.commands)
                    {
                        std::cout << "  $ " << cmd << "\n";
                    }
                }
                continue;
            }
            auto env = node.env_overrides;
            env["MAKEFLAGS"] = "-j" + std::to_string(opts_.jobs);
            if (node.context == core::ExecContext::ChrootRoot ||
                node.context == core::ExecContext::ChrootUnprivileged)
                env["LFS"] = "/";
            auto start = std::chrono::steady_clock::now();
            for (const auto &step : node.steps)
            {
                if (step.role == core::CommandRole::Test && !opts_.run_tests)
                {
                    continue;
                }
                for (const auto &cmd : step.commands)
                {
                    int rc = jail_.run_in_context(
                        node.context, cmd, env,
                        node.context == core::ExecContext::HostCrossUser
                            ? opts_.sources_dir
                            : std::filesystem::path("/sources"));
                    if (rc != 0 && !step.allow_failure)
                    {
                        std::cerr << "[ERROR] Package " << node.node_id
                                  << " failed with exit code " << rc << "\n";
                        return false;
                    }
                }
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
            std::cout << "[OK]    " << node.node_id << " finished in " << elapsed << "s\n";
        }
        if (!opts_.dry_run)
            export_rootfs(plan, opts_.rootfs_dir, opts_.output_file);
        return true;
    }
} // namespace alfs::runner
