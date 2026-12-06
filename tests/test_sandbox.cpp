#include "alfs/runner/NamespaceJail.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

/// @brief Verifies sandbox isolation arguments and quiet/verbose output capture.
///
/// @return Zero when all sandbox checks pass.
int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = fs::temp_directory_path() /
                           ("alfs-next-sandbox-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rootfs = temp_root / "rootfs";
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "sources");

    alfs::runner::NamespaceJail sandbox(rootfs);
    const int status = sandbox.run_in_context(
        alfs::core::ExecContext::HostCrossUser,
        "test ! -w /etc/hostname && "
        "tmpdir=$(mktemp -d /tmp/alfs-next-sandbox.XXXXXX) && "
        "printf temporary > \"$tmpdir/result\" && "
        "test -f \"$tmpdir/result\" && rmdir \"$tmpdir\" && "
        "printf isolated > \"$LFS/etc/sandbox-result\"",
        {}, rootfs / "sources");
    assert(status == 0);

    std::ifstream result(rootfs / "etc" / "sandbox-result");
    std::string contents;
    result >> contents;
    assert(contents == "isolated");

    // Verify bwrap --uid / --gid arguments across execution contexts using a PATH shim
    const auto shim_dir = temp_root / "bin";
    const auto args_log = temp_root / "bwrap-args.txt";
    fs::create_directories(shim_dir);
    const auto shim_path = shim_dir / "bwrap";
    {
        std::ofstream shim(shim_path);
        shim << "#!/bin/sh\n"
             << "printf '%s\\n' \"$@\" > \"" << args_log.string() << "\"\n";
    }
    fs::permissions(shim_path,
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec);

    const char *orig_path_env = std::getenv("PATH");
    const std::string orig_path = orig_path_env ? orig_path_env : "";
    const std::string test_path = shim_dir.string() + (orig_path.empty() ? "" : ":" + orig_path);
    setenv("PATH", test_path.c_str(), 1);

    auto capture_bwrap_args = [&](alfs::core::ExecContext ctx,
                                  const fs::path &workdir)
    {
        fs::remove(args_log);
        const int rc = sandbox.run_in_context(ctx, "true", {}, workdir);
        assert(rc == 0);
        std::vector<std::string> captured;
        std::ifstream in(args_log);
        std::string line;
        while (std::getline(in, line))
            captured.push_back(line);
        return captured;
    };

    auto has_flag_pair = [](const std::vector<std::string> &args,
                            const std::string &flag,
                            const std::string &value) {
        for (size_t i = 0; i + 1 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == value)
                return true;
        }
        return false;
    };

    auto find_mount = [](const std::vector<std::string> &args,
                         const std::string &flag,
                         const std::string &source,
                         const std::string &destination)
    {
        for (size_t i = 0; i + 2 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == source &&
                args[i + 2] == destination)
                return i;
        }
        return args.size();
    };

    auto find_pair = [](const std::vector<std::string> &args,
                        const std::string &flag,
                        const std::string &value)
    {
        for (size_t i = 0; i + 1 < args.size(); ++i)
        {
            if (args[i] == flag && args[i + 1] == value)
                return i;
        }
        return args.size();
    };

    const auto root_args = capture_bwrap_args(
        alfs::core::ExecContext::ChrootRoot, {});
    assert(has_flag_pair(root_args, "--uid", "0"));
    assert(has_flag_pair(root_args, "--gid", "0"));

    const auto unpriv_args = capture_bwrap_args(
        alfs::core::ExecContext::ChrootUnprivileged, {});
    assert(has_flag_pair(unpriv_args, "--uid", "65534"));
    assert(has_flag_pair(unpriv_args, "--gid", "65534"));

    const auto host_args = capture_bwrap_args(
        alfs::core::ExecContext::HostCrossUser, {});
    assert(std::find(host_args.begin(), host_args.end(), "--uid") == host_args.end());
    assert(std::find(host_args.begin(), host_args.end(), "--gid") == host_args.end());

    const fs::path external_workdir = temp_root / "external-workdir";
    fs::create_directories(external_workdir);
    const auto external_workdir_args = capture_bwrap_args(
        alfs::core::ExecContext::HostCrossUser, external_workdir);
    const size_t tmpfs_tmp_index =
        find_pair(external_workdir_args, "--tmpfs", "/tmp");
    const size_t tmpfs_shm_index =
        find_pair(external_workdir_args, "--tmpfs", "/dev/shm");
    const size_t workdir_bind_index = find_mount(
        external_workdir_args, "--bind",
        fs::absolute(external_workdir).lexically_normal().string(),
        fs::absolute(external_workdir).lexically_normal().string());
    const size_t rootfs_bind_index = find_mount(
        external_workdir_args, "--bind", fs::absolute(rootfs).string(),
        fs::absolute(rootfs).string());
    assert(tmpfs_tmp_index < tmpfs_shm_index &&
           tmpfs_shm_index < workdir_bind_index &&
           workdir_bind_index < rootfs_bind_index);
    const auto rootfs_workdir_args = capture_bwrap_args(
        alfs::core::ExecContext::HostCrossUser, rootfs / "sources");
    assert(std::count(rootfs_workdir_args.begin(), rootfs_workdir_args.end(), "--bind") == 1);

    {
        std::ofstream shim(shim_path);
        shim << "#!/bin/sh\n"
             << "while [ \"$1\" != \"--\" ]; do shift; done\n"
             << "shift\n"
             << "exec \"$@\"\n";
    }
    const auto quiet_log = temp_root / "quiet-package.log";
    const int quiet_status = sandbox.run_in_context(
        alfs::core::ExecContext::HostCrossUser,
        "printf 'quiet stdout\\n'; printf 'quiet stderr\\n' >&2",
        {}, rootfs / "sources", "", quiet_log, false);
    assert(quiet_status == 0);
    std::ifstream quiet_output(quiet_log);
    const std::string quiet_contents(
        (std::istreambuf_iterator<char>(quiet_output)),
        std::istreambuf_iterator<char>());
    assert(quiet_contents.find("quiet stdout") != std::string::npos);
    assert(quiet_contents.find("quiet stderr") != std::string::npos);

    const auto verbose_log = temp_root / "verbose-package.log";
    const int verbose_status = sandbox.run_in_context(
        alfs::core::ExecContext::HostCrossUser,
        "printf 'verbose output\\n'",
        {}, rootfs / "sources", "", verbose_log, true);
    assert(verbose_status == 0);
    std::ifstream verbose_output(verbose_log);
    std::string verbose_contents;
    std::getline(verbose_output, verbose_contents);
    assert(verbose_contents == "verbose output");

    if (orig_path_env)
        setenv("PATH", orig_path.c_str(), 1);
    else
        unsetenv("PATH");

    fs::remove_all(temp_root);
    std::cout << "Sandbox containment test passed!\n";
    return 0;
}
