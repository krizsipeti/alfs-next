#include "alfs/runner/Executor.hpp"
#include "test_chroot_environment.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    void create_source_archive(const fs::path &sources,
                               const std::string &directory_name,
                               const std::string &archive_name,
                               const std::string &compression_flag)
    {
        const fs::path source_dir = sources / directory_name;
        fs::create_directories(source_dir);
        {
            std::ofstream source(source_dir / "README");
            source << "source archive test\n";
        }

        const fs::path archive_path = sources / archive_name;
        const pid_t pid = fork();
        if (pid < 0)
            throw std::runtime_error("Unable to start tar for test archive.");
        if (pid == 0)
        {
            const std::vector<std::string> arguments = {
                "tar", compression_flag, archive_path.string(),
                "-C", sources.string(), directory_name};
            std::vector<char *> argv;
            argv.reserve(arguments.size() + 1);
            for (const std::string &argument : arguments)
                argv.push_back(const_cast<char *>(argument.c_str()));
            argv.push_back(nullptr);
            execvp(argv.front(), argv.data());
            _exit(127);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::runtime_error("Unable to create test source archive.");
        fs::remove_all(source_dir);
    }

    alfs::core::BuildPlan make_plan(const alfs::core::PackageNode &node)
    {
        alfs::core::BuildPlan plan;
        plan.profile = "lfs";
        plan.host_requirements_book = "lfs";
        plan.host_requirements_script =
            "#!/bin/bash\nver_check() { :; }\ntrue\n";
        plan.execution_order.push_back(node.node_id);
        plan.nodes.emplace(node.node_id, node);
        return plan;
    }

    bool run_plan(const fs::path &temp_root,
                  const alfs::core::BuildPlan &plan,
                  bool resume = false)
    {
        const fs::path rootfs = temp_root / "rootfs";
        fs::create_directories(rootfs / "sources");
        alfs::runner::BuildOptions options;
        options.rootfs_dir = rootfs;
        options.sources_dir = rootfs / "sources";
        options.log_dir = temp_root / "logs";
        options.output_file = temp_root / "rootfs.tar.zst";
        options.resume = resume;
        alfs::runner::Executor executor(options);
        return executor.execute_plan(plan);
    }

    bool run_plan(const fs::path &temp_root, const alfs::core::PackageNode &node)
    {
        return run_plan(temp_root, make_plan(node));
    }

    alfs::core::PackageNode make_host_package(const std::string &id)
    {
        alfs::core::PackageNode node;
        node.node_id = id;
        node.name = id;
        node.context = alfs::core::ExecContext::HostCrossUser;
        return node;
    }
}

int main()
{
    const fs::path temp_root = fs::current_path() /
        ("alfs-next-source-lifecycle-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path checksum_root = temp_root / "checksums";
    const fs::path sources = checksum_root / "rootfs" / "sources";
    fs::create_directories(sources);

    {
        std::ofstream sha_file(sources / "sha256.txt");
        sha_file << "hello\n";
        std::ofstream md5_file(sources / "md5.txt");
        md5_file << "hello\n";
        std::ofstream download_source(temp_root / "download-source.txt");
        download_source << "downloaded\n";
    }

    auto checksum_node = make_host_package("test:checksums");
    checksum_node.artifacts = {
        {"", "sha256.txt", "sha256",
         "5891B5B522D5DF086D0FF0B110FBD9D21BB4FC7163AF34D08286A2E846F6BE03", false},
        {"", "md5.txt", "md5", "b1946ac92492d2347c6235b4d2611184", false},
        {"file://" + (temp_root / "download-source.txt").string(),
         "downloaded.txt", "sha256",
         "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6", false}};
    const bool checksums_succeeded = run_plan(checksum_root, checksum_node);
    require(checksums_succeeded, "Valid sha256/md5 artifacts should build");
    require(fs::is_regular_file(sources / "downloaded.txt"),
            "Missing artifacts should be downloaded into sources");

    const fs::path bootstrap_root = temp_root / "bootstrap";
    auto bootstrap_package = make_host_package("test:bootstrap");
    bootstrap_package.steps.push_back({
        alfs::core::CommandRole::Build,
        {"test -e \"$LFS/bootstrap-marker\""},
        false});
    auto bootstrap_plan = make_plan(bootstrap_package);
    bootstrap_plan.bootstrap_layout_commands = {"touch \"$LFS/bootstrap-marker\""};
    bootstrap_plan.host_cross_env_script =
        "LFS=$LFS\n"
        "PATH=/usr/bin:/usr/sbin:/bin:/sbin\n"
        "export LFS PATH";
    const bool bootstrap_build_succeeded = run_plan(bootstrap_root, bootstrap_plan);
    require(bootstrap_build_succeeded, "Chapter 4 bootstrap command should execute");
    require(fs::is_regular_file(bootstrap_root / "rootfs" / "bootstrap-marker"),
            "Bootstrap command should create its marker");
    std::ifstream bootstrap_state_file(
        bootstrap_root / "logs" / "build-state.json");
    nlohmann::json bootstrap_state;
    bootstrap_state_file >> bootstrap_state;
    require(bootstrap_state["bootstrap_completed"] == true,
            "Checkpoint should persist completed bootstrap state");

    const fs::path chroot_root = temp_root / "chroot-setup";
    const fs::path chroot_rootfs = chroot_root / "rootfs";
    test_helpers::prepare_chroot_bash(chroot_rootfs);
    auto chroot_package = make_host_package("test:chroot-package");
    chroot_package.context = alfs::core::ExecContext::ChrootRoot;
    chroot_package.steps.push_back({
        alfs::core::CommandRole::Build,
        {"printf package >> /chroot-order"},
        false});
    auto chroot_plan = make_plan(chroot_package);
    chroot_plan.chroot_setup_commands = {"printf setup >> /chroot-order"};
    alfs::runner::BuildOptions chroot_options;
    chroot_options.rootfs_dir = chroot_rootfs;
    chroot_options.sources_dir = chroot_rootfs / "sources";
    chroot_options.log_dir = chroot_root / "logs";
    chroot_options.output_file = chroot_root / "rootfs.tar.zst";
    alfs::runner::Executor chroot_executor(chroot_options);
    require(chroot_executor.execute_plan(chroot_plan),
            "Chapter 7 setup and a chroot-context package should execute");
    std::ifstream chroot_order_file(chroot_rootfs / "chroot-order");
    std::string chroot_order;
    chroot_order_file >> chroot_order;
    require(chroot_order == "setuppackage",
            "Chapter 7 setup should execute inside ChrootRoot before its first package");
    std::ifstream chroot_state_file(chroot_root / "logs" / "build-state.json");
    nlohmann::json chroot_state;
    chroot_state_file >> chroot_state;
    require(chroot_state["version"] == 5 &&
                chroot_state["chroot_setup_completed"] == true,
            "Checkpoint v5 should persist completed Chapter 7 setup");

    const fs::path dry_run_root = temp_root / "dry-run";
    auto dry_run_package = make_host_package("test:dry-run-archive");
    dry_run_package.context = alfs::core::ExecContext::ChrootRoot;
    dry_run_package.artifacts.push_back(
        {"", "dry-run-package.tar.xz", "", "", false});
    dry_run_package.steps.push_back({
        alfs::core::CommandRole::Build, {"make"}, false});
    auto dry_run_plan = make_plan(dry_run_package);
    dry_run_plan.bootstrap_layout_commands = {"mkdir -pv $LFS/tools"};
    dry_run_plan.chroot_setup_commands = {"mkdir -pv /etc"};
    alfs::runner::BuildOptions dry_run_options;
    dry_run_options.rootfs_dir = dry_run_root / "rootfs";
    dry_run_options.sources_dir = dry_run_options.rootfs_dir / "sources";
    dry_run_options.log_dir = dry_run_root / "logs";
    dry_run_options.output_file = dry_run_root / "rootfs.tar.zst";
    dry_run_options.dry_run = true;
    alfs::runner::Executor dry_run_executor(dry_run_options);
    std::ostringstream dry_run_output;
    std::streambuf *original_output = std::cout.rdbuf(dry_run_output.rdbuf());
    const bool dry_run_succeeded = dry_run_executor.execute_plan(dry_run_plan);
    std::cout.rdbuf(original_output);
    require(dry_run_succeeded, "Dry-run should complete successfully");
    require(dry_run_output.str().find("[DRY-RUN BOOTSTRAP] mkdir -pv $LFS/tools") !=
                std::string::npos,
            "Dry-run should display Chapter 4 bootstrap commands");
    require(dry_run_output.str().find("[DRY-RUN CHROOT-SETUP] mkdir -pv /etc") !=
                std::string::npos,
            "Dry-run should display Chapter 7 setup commands before chroot nodes");
    require(dry_run_output.str().find("[DRY-RUN EXTRACT] tar -xf ") !=
                std::string::npos,
            "Dry-run should display primary archive extraction");
    require(dry_run_output.str().find("dry-run-package.tar.xz") !=
                std::string::npos,
            "Dry-run extraction log should include the archive filename");

    const fs::path corrupt_root = temp_root / "corrupt";
    const fs::path corrupt_sources = corrupt_root / "rootfs" / "sources";
    fs::create_directories(corrupt_sources);
    {
        std::ofstream corrupt_file(corrupt_sources / "corrupt.txt");
        corrupt_file << "bad content\n";
    }
    auto corrupt_node = make_host_package("test:corrupt-checksum");
    corrupt_node.artifacts.push_back(
        {"", "corrupt.txt", "sha256", std::string(64, '0'), false});
    bool corrupted_checksum_rejected = false;
    try
    {
        (void)run_plan(corrupt_root, corrupt_node);
    }
    catch (const std::runtime_error &)
    {
        corrupted_checksum_rejected = true;
    }
    require(corrupted_checksum_rejected,
            "Corrupted source checksums must be rejected");

    for (const auto &[suffix, compression] :
         {std::pair{".tar.gz", "-czf"}, std::pair{".tar.xz", "-cJf"}})
    {
        const std::string directory_name =
            suffix == std::string(".tar.gz") ? "gzip-source" : "xz-source";
        const fs::path case_root = temp_root / directory_name;
        const fs::path case_sources = case_root / "rootfs" / "sources";
        fs::create_directories(case_sources);
        const std::string archive_name = directory_name + suffix;
        create_source_archive(case_sources, directory_name, archive_name, compression);

        auto package = make_host_package("test:" + directory_name);
        package.artifacts.push_back({"", archive_name, "", "", false});
        package.steps.push_back({
            alfs::core::CommandRole::Build,
            {"pwd > \"$LFS/build-pwd\""},
            false});
        const bool archive_build_succeeded = run_plan(case_root, package);
        require(archive_build_succeeded, "Local source archive should build");
        require(!fs::exists(case_sources / directory_name),
                "Successful package builds should remove extracted source trees");
        std::ifstream pwd_file(case_root / "rootfs" / "build-pwd");
        std::string build_pwd;
        std::getline(pwd_file, build_pwd);
        require(build_pwd == (case_sources / directory_name).string(),
                "Package commands should run from the extracted source directory");
    }

        const fs::path mismatched_root = temp_root / "mismatched-stem";
        const fs::path mismatched_sources = mismatched_root / "rootfs" / "sources";
        fs::create_directories(mismatched_sources);
        create_source_archive(
            mismatched_sources, "pkg-1.0", "pkg-1.0-src.tar.gz", "-czf");
        auto mismatched_package = make_host_package("test:mismatched-archive-stem");
        mismatched_package.artifacts.push_back(
            {"", "pkg-1.0-src.tar.gz", "", "", false});
        mismatched_package.steps.push_back({
            alfs::core::CommandRole::Build,
            {"if [ ! -e \"$LFS/fail-once\" ]; then "
             "touch \"$LFS/fail-once\"; touch failed-attempt-tree; exit 1; fi; "
             "test ! -e failed-attempt-tree && test -f README && "
             "pwd > \"$LFS/retry-pwd\""},
            false});
        const bool first_mismatched_build_succeeded =
            run_plan(mismatched_root, mismatched_package);
        require(!first_mismatched_build_succeeded,
                "The first mismatched-stem package attempt should fail");
        require(fs::is_regular_file(
                    mismatched_sources / "pkg-1.0" / "failed-attempt-tree"),
                "Failed package source trees should be retained for inspection");

        const bool retried_mismatched_build_succeeded =
            run_plan(mismatched_root, mismatched_package);
        require(retried_mismatched_build_succeeded,
                "Retry should start cleanly for an archive with a mismatched stem");
        require(!fs::exists(mismatched_sources / "pkg-1.0"),
                "Successful retry should clean the extracted directory");
        std::ifstream retry_pwd_file(mismatched_root / "rootfs" / "retry-pwd");
        std::string retry_pwd;
        std::getline(retry_pwd_file, retry_pwd);
        require(retry_pwd == (mismatched_sources / "pkg-1.0").string(),
                "Retry should use the archive's actual top-level directory");

        const fs::path resume_root = temp_root / "resume-extraction";
        const fs::path resume_sources = resume_root / "rootfs" / "sources";
        fs::create_directories(resume_sources);
        create_source_archive(
            resume_sources, "resume-source", "resume-source.tar.gz", "-czf");
        auto resumable_package = make_host_package("test:resume-existing-source-tree");
        resumable_package.artifacts.push_back(
            {"", "resume-source.tar.gz", "", "", false});
        alfs::core::BuildStep setup_step{
            alfs::core::CommandRole::Build, {"touch completed-setup"}, false};
        setup_step.resume_unit = "setup";
        resumable_package.steps.push_back(setup_step);
        resumable_package.steps.push_back({
            alfs::core::CommandRole::Build,
            {"if [ ! -e \"$LFS/resume-failure-marker\" ]; then "
             "touch \"$LFS/resume-failure-marker\"; exit 1; fi; "
             "test -f README && touch \"$LFS/resume-success-marker\""},
            false});
        const auto resumable_plan = make_plan(resumable_package);
        const bool first_resume_build_succeeded = run_plan(resume_root, resumable_plan);
        require(!first_resume_build_succeeded,
                "First resumable build should stop after its recorded setup step");
        require(fs::is_directory(resume_sources / "resume-source"),
                "Resumable build should retain the source tree");
        {
            std::ofstream invalid_archive(resume_sources / "resume-source.tar.gz",
                                          std::ios::trunc);
            invalid_archive << "not a tar archive\n";
        }
        const bool resumed_build_succeeded = run_plan(resume_root, resumable_plan, true);
        require(resumed_build_succeeded,
                "Resume should reuse the existing source tree without extracting the archive again");
        require(fs::is_regular_file(resume_root / "rootfs" / "resume-success-marker"),
                "Resumed package step should complete");
        require(!fs::exists(resume_sources / "resume-source"),
                "Resumed package success should clean the source tree");

    const fs::path failure_root = temp_root / "failure";
    const fs::path failure_sources = failure_root / "rootfs" / "sources";
    fs::create_directories(failure_sources);
    create_source_archive(
        failure_sources, "failed-source", "failed-source.tar.gz", "-czf");
    auto failing_package = make_host_package("test:failed-source");
    failing_package.artifacts.push_back(
        {"", "failed-source.tar.gz", "", "", false});
    failing_package.steps.push_back({
        alfs::core::CommandRole::Build, {"false"}, false});
    const bool failing_build_succeeded = run_plan(failure_root, failing_package);
    require(!failing_build_succeeded, "Failing package command should fail the build");
    require(fs::is_directory(failure_sources / "failed-source"),
            "Failed package commands should preserve their extracted tree");

    const fs::path group_root = temp_root / "group";
    const fs::path group_sources = group_root / "rootfs" / "sources";
    fs::create_directories(group_sources);
    create_source_archive(
        group_sources, "group-source", "group-source.tar.gz", "-czf");
    auto group_package = make_host_package("test:package-group");
    group_package.artifacts.push_back(
        {"", "group-source.tar.gz", "", "", false});
    alfs::core::BuildStep group_step{
        alfs::core::CommandRole::Build,
        {"test ! -d \"$LFS/sources/group-source\""},
        false};
    group_step.resume_unit = "package:group-source.tar.gz";
    group_package.steps.push_back(group_step);
    const bool group_build_succeeded = run_plan(group_root, group_package);
    require(group_build_succeeded, "Grouped package recipe should execute");
    require(!fs::exists(group_sources / "group-source"),
            "Grouped package recipes should not trigger automatic extraction");

    fs::remove_all(temp_root);
    std::cout << "Source artifact lifecycle test passed!\n";
    return 0;
}
