#include "alfs/runner/Executor.hpp"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>

namespace alfs::runner
{
    Executor::Executor(BuildOptions opts)
        : opts_(std::move(opts)), jail_(opts_.rootfs_dir) {}
    bool Executor::execute_plan(const core::BuildPlan &plan)
    {
        std::filesystem::create_directories(opts_.log_dir);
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
            auto start = std::chrono::steady_clock::now();
            for (const auto &step : node.steps)
            {
                if (step.role == core::CommandRole::Test && !opts_.run_tests)
                {
                    continue;
                }
                for (const auto &cmd : step.commands)
                {
                    int rc = jail_.run_in_context(node.context, cmd, env, "/sources");
                    if (rc != 0 && !step.allow_failure)
                    {
                        std::cerr << "[ERROR] Package " << node.node_id
                                  << " failed with exit code " << rc << "\n";
                        return false;
                    }
                }
            }
            auto elapsed = std::chrono::duration(
                               std::chrono::steady_clock::now() - start)
                               .count();
            std::cout << "[OK]    " << node.node_id << " finished in " << elapsed << "s\n";
        }
        return true;
    }
} // namespace alfs::runner
