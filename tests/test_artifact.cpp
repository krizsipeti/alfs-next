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
    alfs::runner::Executor executor(options);
    assert(executor.execute_plan(alfs::core::BuildPlan{}));
    assert(fs::is_regular_file(output));
    assert(fs::file_size(output) > 0);

    int pipe_fds[2];
    assert(pipe(pipe_fds) == 0);
    const pid_t pid = fork();
    assert(pid >= 0);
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
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(listing.find("etc/release") != std::string::npos);
    assert(listing.find("ALFS-BUILD.json") != std::string::npos);
    assert(listing.find("sources") == std::string::npos);

    fs::remove_all(temp_root);
    std::cout << "Artifact export test passed!\n";
    return 0;
}
