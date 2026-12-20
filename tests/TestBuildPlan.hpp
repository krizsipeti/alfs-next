#pragma once

/// @file TestBuildPlan.hpp
/// @brief Plans, source archives, and executor runs shared by the build tests.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/Executor.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::test
{
/// @brief Creates a test source archive with an optional executable configure script.
///
/// @param sources Directory receiving the archive.
/// @param directory_name Top-level source directory stored in the archive.
/// @param archive_name Archive filename created under sources.
/// @param compression_flag Tar creation mode such as -czf or -cJf.
/// @param configure_script Optional configure script content stored in the source tree.
/// @return None.
/// @throws std::runtime_error If tar cannot be started or the archive cannot be created.
inline void create_source_archive(const std::filesystem::path &sources,
                                  const std::string &directory_name,
                                  const std::string &archive_name,
                                  const std::string &compression_flag,
                                  std::string_view configure_script = {})
{
    const std::filesystem::path source_dir = sources / directory_name;
    std::filesystem::create_directories(source_dir);
    {
        std::ofstream source(source_dir / "README");
        source << "source archive test\n";
    }
    if (!configure_script.empty())
    {
        std::ofstream configure(source_dir / "configure");
        configure << configure_script;
        configure.close();
        if (!configure)
            throw std::runtime_error("Unable to create the test configure script.");
        std::filesystem::permissions(
            source_dir / "configure",
            std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                std::filesystem::perms::others_exec);
    }

    const std::filesystem::path archive_path = sources / archive_name;
    const pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("Unable to start tar for test archive.");
    if (pid == 0)
    {
        const std::vector<std::string> arguments = {"tar", compression_flag, archive_path.string(),
                                                    "-C",  sources.string(), directory_name};
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string &argument : arguments)
            argv.push_back(const_cast<char *>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("Unable to create test source archive.");
    std::filesystem::remove_all(source_dir);
}

/// @brief Returns a plan that builds one package.
///
/// @param node The package.
/// @return LFS plan with a host requirements script that always passes.
/// @throws None.
inline alfs::core::BuildPlan make_plan(const alfs::core::PackageNode &node)
{
    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.execution_order.push_back(node.node_id);
    plan.nodes.emplace(node.node_id, node);
    return plan;
}

/// @brief Executes a plan using isolated paths and an optional persistent source cache.
///
/// @param temp_root Directory reserved for the build's rootfs and logs.
/// @param plan Build plan to execute.
/// @param resume Whether to resume from a prior checkpoint.
/// @param cache_dir Optional persistent cache for downloaded artifacts.
/// @return True when the build plan succeeds.
/// @throws std::runtime_error If the executor encounters an invalid plan or artifact.
inline bool run_plan(const std::filesystem::path &temp_root, const alfs::core::BuildPlan &plan,
                     bool resume = false, const std::filesystem::path &cache_dir = {})
{
    const std::filesystem::path rootfs = temp_root / "rootfs";
    std::filesystem::create_directories(rootfs / "sources");
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = temp_root / "logs";
    options.output_file = temp_root / "rootfs.tar.zst";
    options.resume = resume;
    options.cache_dir = cache_dir;
    alfs::runner::Executor executor(options);
    return executor.execute_plan(plan);
}

/// @brief Executes a plan that builds one package, using isolated paths.
///
/// @param temp_root Directory reserved for the build's rootfs and logs.
/// @param node Package to build.
/// @return True when the build succeeds.
/// @throws std::runtime_error If the executor encounters an invalid plan or artifact.
inline bool run_plan(const std::filesystem::path &temp_root, const alfs::core::PackageNode &node)
{
    return run_plan(temp_root, make_plan(node));
}

/// @brief Executes a plan using caller-supplied sandbox and optimization options.
///
/// @param temp_root Directory reserved for the build's rootfs and logs.
/// @param plan Build plan to execute.
/// @param options Options whose test-specific values are retained.
/// @return True when the build plan succeeds.
/// @throws std::runtime_error If the executor encounters an invalid plan or filesystem error.
inline bool run_plan_with_options(const std::filesystem::path &temp_root,
                                  const alfs::core::BuildPlan &plan,
                                  alfs::runner::BuildOptions options)
{
    const std::filesystem::path rootfs = temp_root / "rootfs";
    std::filesystem::create_directories(rootfs / "sources");
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = temp_root / "logs";
    options.output_file = temp_root / "rootfs.tar.zst";
    alfs::runner::Executor executor(options);
    return executor.execute_plan(plan);
}

/// @brief Returns a package that builds on the host as the cross-build user.
///
/// @param id Node ID, also used as its name.
/// @return Package without sources or steps.
/// @throws None.
inline alfs::core::PackageNode make_host_package(const std::string &id)
{
    alfs::core::PackageNode node;
    node.node_id = id;
    node.name = id;
    node.context = alfs::core::ExecContext::HostCrossUser;
    return node;
}

/// @brief Reads a whole file into a string.
/// @param path File to read.
/// @return File contents, or empty when it cannot be read.
/// @throws None.
inline std::string read_text(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Runs a plan with source downloads that never retry, capturing stdout.
/// @param root Build root.
/// @param node Single package to build.
/// @param options Options with mirrors or a cache directory.
/// @param output Receives the captured standard output.
/// @return True when the build succeeds.
/// @throws std::runtime_error If the executor fails unexpectedly.
inline bool run_quiet(const std::filesystem::path &root, const alfs::core::PackageNode &node,
                      alfs::runner::BuildOptions options, std::string &output)
{
    options.download_retries = 0;
    options.allow_file_urls = true; // local fixtures
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        succeeded = run_plan_with_options(root, make_plan(node), std::move(options));
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    output = captured.str();
    return succeeded;
}
} // namespace alfs::test
