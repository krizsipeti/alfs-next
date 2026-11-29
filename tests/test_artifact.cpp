#include "alfs/runner/Executor.hpp"
#include <cassert>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = fs::temp_directory_path() /
                           ("alfs-next-artifact-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rootfs = temp_root / "rootfs";
    const auto output = temp_root / "rootfs.tar.zst";
    const auto host_check_marker = temp_root / "host-check-ran";
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "sources");
    {
        std::ofstream file(rootfs / "etc" / "release");
        file << "alfs-next test rootfs\n";
        std::ofstream source(rootfs / "sources" / "cache");
        source << "excluded build cache\n";
    }

    alfs::runner::BuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.output_file = output;
    options.log_dir = temp_root / "logs";
    alfs::core::BuildPlan plan;
    plan.profile = "blfs-mlfs";
    plan.host_requirements_book = "mlfs";
    plan.host_requirements_script =
        "#!/bin/bash\nver_check() { :; }\ntouch " + host_check_marker.string() + "\n";
    alfs::core::PackageNode package;
    package.node_id = "test:after-host-check";
    package.name = "After host check";
    package.context = alfs::core::ExecContext::HostCrossUser;
    package.steps.push_back({
        alfs::core::CommandRole::Build,
        {"test -e " + host_check_marker.string() + " && touch \"$LFS/host-check-ran-first\""},
        false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);
    alfs::runner::Executor executor(options);
    const bool initial_build_succeeded = executor.execute_plan(plan);
    assert(initial_build_succeeded);
    assert(fs::exists(host_check_marker));
    assert(fs::exists(rootfs / "host-check-ran-first"));
    assert(fs::is_regular_file(output));
    assert(fs::file_size(output) > 0);

    fs::remove(host_check_marker);
    fs::remove(output);
    options.resume = true;
    alfs::runner::Executor resumed_executor(options);
    const bool resumed_build_succeeded = resumed_executor.execute_plan(plan);
    assert(resumed_build_succeeded);
    assert(!fs::exists(host_check_marker));
    assert(fs::is_regular_file(output));

    int pipe_fds[2];
    if (pipe(pipe_fds) != 0)
        return 1;
    const pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0)
    {
        close(pipe_fds[0]);
        dup2(pipe_fds[1], STDOUT_FILENO);
        close(pipe_fds[1]);
        execlp("tar", "tar", "--zstd", "-tf", output.c_str(), nullptr);
        _exit(127);
    }
    close(pipe_fds[1]);
    std::string listing;
    std::array<char, 1024> buffer{};
    ssize_t count = 0;
    while ((count = read(pipe_fds[0], buffer.data(), buffer.size())) > 0)
        listing.append(buffer.data(), static_cast<size_t>(count));
    close(pipe_fds[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        return 1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(listing.find("etc/release") != std::string::npos);
    assert(listing.find("ALFS-BUILD.json") != std::string::npos);
    assert(listing.find("sources") == std::string::npos);

    fs::remove_all(temp_root);
    std::cout << "Artifact export test passed!\n";
    return 0;
}
