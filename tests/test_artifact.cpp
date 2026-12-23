#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/Executor.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Lists a compressed tar archive like `tar -tv`, read in-process.
///
/// @param archive Archive file to inspect.
/// @param numeric_owner Whether to show numeric UID/GID values instead of names.
/// @return One "owner name" line per member.
/// @throws std::runtime_error If the archive cannot be read.
std::string read_tar_listing(const std::filesystem::path &archive, bool numeric_owner)
{
    std::string listing;
    for (const alfs::runner::ArchiveMemberInfo &member : alfs::runner::list_archive(archive))
    {
        const std::string owner =
            numeric_owner || member.uname.empty() || member.gname.empty()
                ? std::to_string(member.uid) + "/" + std::to_string(member.gid)
                : member.uname + "/" + member.gname;
        listing += owner + " " + member.name + "\n";
    }
    return listing;
}
} // namespace

/// @brief Verifies exported rootfs contents and their archived numeric ownership.
///
/// @return Zero when packaging and ownership assertions pass.
/// @throws std::runtime_error If fixture creation or ownership checks fail.
int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = alfs::test::make_temp_dir("alfs-next-artifact");
    const auto rootfs = temp_root / "rootfs";
    const auto output = temp_root / "rootfs.tar.zst";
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
        std::ofstream dbus(rootfs / "usr" / "libexec" / "dbus-daemon-launch-helper");
        dbus << "dbus helper\n";
        std::ofstream unowned(rootfs / "usr" / "lib" / "unowned");
        unowned << "default root ownership\n";
        std::ofstream long_path_file(rootfs / "usr" / "libexec" / long_filename);
        long_path_file << "PAX path ownership\n";
        std::ofstream source(rootfs / "sources" / "cache");
        source << "excluded build cache\n";
        std::ofstream temporary(rootfs / "tmp" / "mapped-but-excluded");
        temporary << "temporary ownership is not exported\n";
        std::ofstream linked(rootfs / "usr" / "lib" / "linked");
        linked << "recorded through an absolute directory link\n";
    }
    // lib64 -> /usr/lib is resolved inside the rootfs, never against the host's /usr/lib.
    fs::create_directory_symlink("/usr/lib", rootfs / "usr" / "lib64");
    // A run of the same PID (containers) left its staging directory behind.
    fs::create_directories(temp_root / (".alfs-output-" + std::to_string(::getpid())));

    alfs::runner::BuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.output_file = output;
    options.log_dir = temp_root / "logs";
    fs::create_directories(options.log_dir);
    // A rootless build records the owners in the rootfs's own ownership map.
    const fs::path own_map = rootfs / "var" / "lib" / "alfs" / "ownership-map.tsv";
    fs::create_directories(own_map.parent_path());
    {
        std::ofstream ownership_map(own_map);
        ownership_map << "/usr/libexec/dbus-daemon-launch-helper\t0\t18\n"
                      << "/home/tester\t1000\t1000\n"
                      << "/usr/libexec/" << long_filename << "\t123\t456\n"
                      << "/tmp/mapped-but-excluded\t55\t66\n"
                      << "/sources/cache\t55\t66\n"
                      << "/etc/release/was-a-directory\t77\t77\n" // parent is now a file
                      << "/usr/lib64/linked\t321\t654\n";
        require(static_cast<bool>(ownership_map), "Unable to write the ownership-map fixture.");
    }
    alfs::core::BuildPlan plan;
    plan.profile = "blfs-mlfs";
    plan.host_requirements_book = "mlfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\necho 'OK: host check ran'\n";
    alfs::core::PackageNode package;
    package.node_id = "test:after-host-check";
    package.name = "After host check";
    package.context = alfs::core::ExecContext::HostCrossUser;
    package.steps.push_back(
        {alfs::core::CommandRole::Build, {"touch \"$LFS/host-check-ran-first\""}, false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);
    // The script runs in a read-only sandbox, so it is seen by its output.
    const auto run_and_capture =
        [&plan](const alfs::runner::BuildOptions &build_options, std::string &printed)
    {
        const std::ostringstream captured;
        std::streambuf *const previous = std::cout.rdbuf(captured.rdbuf());
        bool succeeded = false;
        try
        {
            alfs::runner::Executor executor(build_options);
            succeeded = executor.execute_plan(plan);
        }
        catch (...)
        {
            std::cout.rdbuf(previous);
            throw;
        }
        std::cout.rdbuf(previous);
        printed = captured.str();
        std::cout << printed;
        return succeeded;
    };
    std::string printed;
    const bool initial_build_succeeded = run_and_capture(options, printed);
    require(initial_build_succeeded, "Initial artifact build should succeed.");
    require(printed.find("OK: host check ran") != std::string::npos,
            "The host requirements script should run.");
    require(fs::exists(rootfs / "host-check-ran-first"),
            "The package command should run in the target rootfs.");
    require(fs::is_regular_file(output) && fs::file_size(output) > 0,
            "The initial rootfs archive should be created.");
    const std::string initial_listing = read_tar_listing(output, true);
    require(initial_listing.find("0/18") != std::string::npos &&
                initial_listing.find("./usr/libexec/dbus-daemon-launch-helper") !=
                    std::string::npos,
            "The archive takes the owners from the rootfs's own ownership map.");

    // A rootfs built before the map moved into it has the map in its build's logs:
    // resuming that build moves the map into the rootfs.
    fs::rename(own_map, options.log_dir / "ownership-map.tsv");
    fs::remove(output);
    options.resume = true;
    const bool resumed_build_succeeded = run_and_capture(options, printed);
    require(resumed_build_succeeded, "Resumed artifact build should succeed.");
    require(printed.find("OK: host check ran") == std::string::npos,
            "Resume should not rerun the completed host requirements check.");
    require(printed.find("[OWNERS] Moved ") != std::string::npos && fs::is_regular_file(own_map) &&
                !fs::exists(options.log_dir / "ownership-map.tsv"),
            "Resume should move the logs' ownership map into the rootfs.");
    require(fs::is_regular_file(output), "Resume should regenerate the rootfs archive.");

    const std::string listing = read_tar_listing(output, true);
    require(listing.find("etc/release") != std::string::npos,
            "The archive should include the target rootfs.");
    require(listing.find("ALFS-BUILD.json") != std::string::npos,
            "The archive should include build metadata.");
    require(listing.find("sources") == std::string::npos,
            "The archive must exclude the sources directory.");
    require(listing.find("0/18") != std::string::npos &&
                listing.find("./usr/libexec/dbus-daemon-launch-helper") != std::string::npos,
            "The dbus helper should retain archived ownership 0/18.");
    require(listing.find("1000/1000") != std::string::npos &&
                listing.find("./home/tester") != std::string::npos,
            "The tester home directory should retain archived ownership 1000/1000.");
    require(listing.find("0/0") != std::string::npos &&
                listing.find("./usr/lib/unowned") != std::string::npos,
            "Unrecorded rootfs files should remain owned by 0/0 in the archive.");
    require(listing.find("0/0") != std::string::npos &&
                listing.find("./tmp/mapped-but-excluded") != std::string::npos &&
                listing.find("55/66") == std::string::npos,
            "Ownership entries under /tmp should be ignored during export.");
    require(listing.find("123/456") != std::string::npos &&
                listing.find("./usr/libexec/" + long_filename.substr(0, 50)) != std::string::npos,
            "PAX path entries should retain their recorded UID/GID values.");
    require(listing.find("321/654") != std::string::npos &&
                listing.find("./usr/lib/linked") != std::string::npos,
            "An entry recorded through an absolute directory link keeps its owner.");
    require(listing.find("77/77") == std::string::npos,
            "An entry whose parent became a file is dropped, not an error.");
    const std::string named_listing = read_tar_listing(output, false);
    require(named_listing.find("root/messagebus") != std::string::npos &&
                named_listing.find("./usr/libexec/dbus-daemon-launch-helper") != std::string::npos,
            "The archive should include target user and group names when available.");
    require(named_listing.find("tester/tester") != std::string::npos &&
                named_listing.find("./home/tester") != std::string::npos,
            "The archive should include tester names from target account databases.");

    fs::remove_all(temp_root);
    std::cout << "Artifact export test passed!\n";
    return 0;
}
