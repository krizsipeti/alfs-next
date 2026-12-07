#include "alfs/runner/Executor.hpp"
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
    /// @brief Fails the artifact regression test when an archive condition is unmet.
    ///
    /// @param condition Whether the checked condition holds.
    /// @param message Explanation reported for a failed condition.
    /// @return None.
    /// @throws std::runtime_error If the condition is false.
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    /// @brief Reads a verbose listing of a compressed tar archive.
    ///
    /// @param archive Archive file to inspect.
    /// @param numeric_owner Whether tar should display numeric UID/GID values.
    /// @return Complete listing printed by tar.
    /// @throws std::runtime_error If tar cannot be started or fails to read the archive.
    std::string read_tar_listing(
        const std::filesystem::path &archive,
        bool numeric_owner)
    {
        int pipe_fds[2];
        if (pipe(pipe_fds) != 0)
            throw std::runtime_error("Unable to create the tar listing pipe.");
        const pid_t child = fork();
        if (child < 0)
        {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
            throw std::runtime_error("Unable to start tar for archive inspection.");
        }
        if (child == 0)
        {
            close(pipe_fds[0]);
            if (dup2(pipe_fds[1], STDOUT_FILENO) < 0)
                _exit(126);
            close(pipe_fds[1]);
            if (numeric_owner)
                execlp(
                    "tar", "tar", "--zstd", "--numeric-owner", "-tvf",
                    archive.c_str(), nullptr);
            else
                execlp(
                    "tar", "tar", "--zstd", "-tvf",
                    archive.c_str(), nullptr);
            _exit(127);
        }

        close(pipe_fds[1]);
        std::string listing;
        std::array<char, 1024> buffer{};
        while (true)
        {
            const ssize_t count =
                read(pipe_fds[0], buffer.data(), buffer.size());
            if (count > 0)
            {
                listing.append(buffer.data(), static_cast<std::size_t>(count));
                continue;
            }
            if (count == 0)
                break;
            if (errno == EINTR)
                continue;
            close(pipe_fds[0]);
            throw std::runtime_error("Unable to read the tar listing.");
        }
        close(pipe_fds[0]);
        int status = 0;
        while (waitpid(child, &status, 0) < 0)
        {
            if (errno != EINTR)
                throw std::runtime_error("Unable to wait for tar inspection.");
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::runtime_error("Tar could not inspect the compressed archive.");
        return listing;
    }
}

/// @brief Verifies exported rootfs contents and their archived numeric ownership.
///
/// @return Zero when packaging and ownership assertions pass.
/// @throws std::runtime_error If fixture creation or ownership checks fail.
int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = fs::temp_directory_path() /
                           ("alfs-next-artifact-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rootfs = temp_root / "rootfs";
    const auto output = temp_root / "rootfs.tar.zst";
    const auto host_check_marker = temp_root / "host-check-ran";
    const std::string long_filename(120, 'x');
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "sources");
    fs::create_directories(rootfs / "usr" / "libexec");
    fs::create_directories(rootfs / "usr" / "lib");
    fs::create_directories(rootfs / "home" / "tester");
    fs::create_directories(rootfs / "tmp");
    {
        std::ofstream file(rootfs / "etc" / "release");
        file << "alfs-next test rootfs\n";
        std::ofstream passwd(rootfs / "etc" / "passwd");
        passwd << "root:x:0:0:root:/root:/bin/bash\n"
               << "tester:x:1000:1000:tester:/home/tester:/bin/bash\n";
        std::ofstream group(rootfs / "etc" / "group");
        group << "root:x:0:\n"
              << "messagebus:x:18:\n"
              << "tester:x:1000:\n";
        std::ofstream dbus(rootfs / "usr" / "libexec" /
                           "dbus-daemon-launch-helper");
        dbus << "dbus helper\n";
        std::ofstream unowned(rootfs / "usr" / "lib" / "unowned");
        unowned << "default root ownership\n";
        std::ofstream long_path_file(
            rootfs / "usr" / "libexec" / long_filename);
        long_path_file << "PAX path ownership\n";
        std::ofstream source(rootfs / "sources" / "cache");
        source << "excluded build cache\n";
        std::ofstream temporary(rootfs / "tmp" / "mapped-but-excluded");
        temporary << "temporary ownership is not exported\n";
    }

    alfs::runner::BuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.output_file = output;
    options.log_dir = temp_root / "logs";
    fs::create_directories(options.log_dir);
    {
        std::ofstream ownership_map(options.log_dir / "ownership-map.tsv");
        ownership_map << "/usr/libexec/dbus-daemon-launch-helper\t0\t18\n"
                      << "/home/tester\t1000\t1000\n"
                      << "/usr/libexec/" << long_filename << "\t123\t456\n"
                      << "/tmp/mapped-but-excluded\t55\t66\n"
                      << "/sources/cache\t55\t66\n";
        require(
            static_cast<bool>(ownership_map),
            "Unable to write the ownership-map fixture.");
    }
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
        {"touch \"$LFS/host-check-ran-first\""},
        false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);
    alfs::runner::Executor executor(options);
    const bool initial_build_succeeded = executor.execute_plan(plan);
    require(initial_build_succeeded, "Initial artifact build should succeed.");
    require(
        fs::exists(host_check_marker),
        "The host requirements script should create its marker.");
    require(
        fs::exists(rootfs / "host-check-ran-first"),
        "The package command should run in the target rootfs.");
    require(
        fs::is_regular_file(output) && fs::file_size(output) > 0,
        "The initial rootfs archive should be created.");

    fs::remove(host_check_marker);
    fs::remove(output);
    options.resume = true;
    alfs::runner::Executor resumed_executor(options);
    const bool resumed_build_succeeded = resumed_executor.execute_plan(plan);
    require(resumed_build_succeeded, "Resumed artifact build should succeed.");
    require(
        !fs::exists(host_check_marker),
        "Resume should not rerun the completed host requirements check.");
    require(
        fs::is_regular_file(output),
        "Resume should regenerate the rootfs archive.");

    const std::string listing = read_tar_listing(output, true);
    require(
        listing.find("etc/release") != std::string::npos,
        "The archive should include the target rootfs.");
    require(
        listing.find("ALFS-BUILD.json") != std::string::npos,
        "The archive should include build metadata.");
    require(
        listing.find("sources") == std::string::npos,
        "The archive must exclude the sources directory.");
    require(
        listing.find("0/18") != std::string::npos &&
            listing.find("./usr/libexec/dbus-daemon-launch-helper") !=
                std::string::npos,
        "The dbus helper should retain archived ownership 0/18.");
    require(
        listing.find("1000/1000") != std::string::npos &&
            listing.find("./home/tester") != std::string::npos,
        "The tester home directory should retain archived ownership 1000/1000.");
    require(
        listing.find("0/0") != std::string::npos &&
            listing.find("./usr/lib/unowned") != std::string::npos,
        "Unrecorded rootfs files should remain owned by 0/0 in the archive.");
    require(
        listing.find("0/0") != std::string::npos &&
            listing.find("./tmp/mapped-but-excluded") != std::string::npos &&
            listing.find("55/66") == std::string::npos,
        "Ownership entries under /tmp should be ignored during export.");
    require(
        listing.find("123/456") != std::string::npos &&
            listing.find(
                "./usr/libexec/" + long_filename.substr(0, 50)) !=
                std::string::npos,
        "PAX path entries should retain their recorded UID/GID values.");
    const std::string named_listing = read_tar_listing(output, false);
    require(
        named_listing.find("root/messagebus") != std::string::npos &&
            named_listing.find("./usr/libexec/dbus-daemon-launch-helper") !=
                std::string::npos,
        "The archive should include target user and group names when available.");
    require(
        named_listing.find("tester/tester") != std::string::npos &&
            named_listing.find("./home/tester") != std::string::npos,
        "The archive should include tester names from target account databases.");

    fs::remove_all(temp_root);
    std::cout << "Artifact export test passed!\n";
    return 0;
}
