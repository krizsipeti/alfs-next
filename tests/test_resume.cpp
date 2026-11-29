#include "alfs/runner/Executor.hpp"
#include "test_chroot_environment.hpp"
#include <array>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <openssl/evp.h>
#include <sstream>
#include <stdexcept>
#include <string>

namespace
{
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    std::string version_four_fingerprint(const alfs::core::BuildPlan &plan)
    {
        nlohmann::json serialized_plan = plan;
        serialized_plan.erase("chroot_setup_commands");
        serialized_plan.erase("system");
        const std::string serialized = serialized_plan.dump();
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int digest_size = 0;
        if (EVP_Digest(serialized.data(), serialized.size(), digest.data(),
                       &digest_size, EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("Unable to calculate test plan fingerprint.");

        std::ostringstream result;
        result << std::hex << std::setfill('0');
        for (unsigned int i = 0; i < digest_size; ++i)
            result << std::setw(2) << static_cast<unsigned int>(digest[i]);
        return result.str();
    }

    std::string version_five_fingerprint(const alfs::core::BuildPlan &plan)
    {
        nlohmann::json serialized_plan = plan;
        serialized_plan.erase("system");
        const std::string serialized = serialized_plan.dump();
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int digest_size = 0;
        if (EVP_Digest(serialized.data(), serialized.size(), digest.data(),
                       &digest_size, EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("Unable to calculate test plan fingerprint.");

        std::ostringstream result;
        result << std::hex << std::setfill('0');
        for (unsigned int i = 0; i < digest_size; ++i)
            result << std::setw(2) << static_cast<unsigned int>(digest[i]);
        return result.str();
    }
}

int main()
{
    namespace fs = std::filesystem;
    using namespace alfs::core;
    using namespace alfs::runner;

    const auto temp_root = fs::current_path() /
                           ("alfs-next-resume-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rootfs = temp_root / "rootfs";
    const auto log_dir = temp_root / "logs";
    fs::create_directories(rootfs);
    test_helpers::prepare_chroot_bash(rootfs);
    {
        std::ofstream fail_marker(rootfs / "fail");
        fail_marker << "fail the second node once\n";
    }

    BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.execution_order = {
        "test:first", "glfs:xorg7-lib", "test:chroot",
        "test:chroot-unprivileged"};
    plan.chroot_setup_commands = {"printf chroot-setup >> /chroot-order"};
    PackageNode first;
    first.node_id = "test:first";
    first.name = "First";
    first.context = ExecContext::HostCrossUser;
    first.steps.push_back({CommandRole::Build, {"printf first >> \"$LFS/resume-log\""}, false});
    PackageNode group;
    group.node_id = "glfs:xorg7-lib";
    group.name = "Xorg Libraries";
    group.context = ExecContext::HostCrossUser;
    BuildStep package_list{CommandRole::Build, {"printf prepared >> \"$LFS/resume-log\""}, false};
    package_list.resume_unit = "download:list";
    group.steps.push_back(package_list);
    BuildStep libx11{CommandRole::Build, {"printf libX11 >> \"$LFS/resume-log\""}, false};
    libx11.resume_unit = "package:libX11-1.tar.xz";
    group.steps.push_back(libx11);
    BuildStep libxext{
        CommandRole::Build,
        {"if [ -e \"$LFS/fail\" ]; then exit 1; fi; printf libXext >> \"$LFS/resume-log\""},
        false};
    libxext.resume_unit = "package:libXext-2.tar.xz";
    group.steps.push_back(libxext);
    plan.nodes.emplace(first.node_id, first);
    plan.nodes.emplace(group.node_id, group);
    PackageNode chroot;
    chroot.node_id = "test:chroot";
    chroot.name = "Chroot package";
    chroot.context = ExecContext::ChrootRoot;
    chroot.steps.push_back({
        CommandRole::Build, {"printf chroot-package >> /chroot-order"}, false});
    plan.nodes.emplace(chroot.node_id, chroot);
    PackageNode chroot_unprivileged;
    chroot_unprivileged.node_id = "test:chroot-unprivileged";
    chroot_unprivileged.name = "Unprivileged chroot package";
    chroot_unprivileged.context = ExecContext::ChrootUnprivileged;
    chroot_unprivileged.steps.push_back({
        CommandRole::Build,
        {R"(test "$EUID" -eq 65534 && test "$TERM" = xterm-256color && test "$PATH" = /usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin && test "$PS1" = '(lfs chroot) \u:\w\$ ')"},
        false});
    plan.nodes.emplace(
        chroot_unprivileged.node_id, chroot_unprivileged);

    BuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = log_dir;
    options.output_file = temp_root / "rootfs.tar.zst";

    Executor initial_build(options);
    const bool initial_build_succeeded = initial_build.execute_plan(plan);
    assert(!initial_build_succeeded);

    const auto checkpoint_path = log_dir / "build-state.json";
    std::ifstream checkpoint_file(checkpoint_path);
    assert(checkpoint_file);
    nlohmann::json checkpoint;
    checkpoint_file >> checkpoint;
    require(checkpoint["version"] == 6,
            "Build checkpoints should use schema version 6");
    assert(checkpoint["host_requirements_passed"] == true);
    assert(checkpoint["bootstrap_completed"] == true);
    require(checkpoint["chroot_setup_completed"] == false,
            "Chapter 7 setup should remain incomplete before reaching a chroot node");
    assert(checkpoint["completed_nodes"] == nlohmann::json::array({"test:first"}));
    assert(checkpoint["completed_units"].size() == 2);
    assert(checkpoint["completed_units"][0]["unit_id"] == "download:list");
    assert(checkpoint["completed_units"][1]["unit_id"] == "package:libX11-1.tar.xz");

    checkpoint["version"] = 4;
    checkpoint.erase("chroot_setup_completed");
    checkpoint.erase("system_config_completed");
    checkpoint["plan_fingerprint"] = version_four_fingerprint(plan);
    {
        std::ofstream legacy_checkpoint(checkpoint_path, std::ios::trunc);
        legacy_checkpoint << checkpoint.dump(2) << '\n';
        require(static_cast<bool>(legacy_checkpoint),
                "Unable to prepare a version 4 checkpoint for migration testing");
    }

    fs::remove(rootfs / "fail");
    options.resume = true;

    auto changed_plan = plan;
    changed_plan.nodes.at("glfs:xorg7-lib").steps[2].commands[0] = "true";
    bool changed_plan_rejected = false;
    try
    {
        Executor mismatched_resume(options);
        mismatched_resume.execute_plan(changed_plan);
    }
    catch (const std::runtime_error &error)
    {
        changed_plan_rejected =
            std::string(error.what()) == "Build checkpoint does not match the current plan.";
    }
    require(changed_plan_rejected,
            "Version 4 checkpoints should reject a changed plan");

    options.run_tests = true;
    bool changed_test_setting_rejected = false;
    try
    {
        Executor mismatched_resume(options);
        mismatched_resume.execute_plan(plan);
    }
    catch (const std::runtime_error &error)
    {
        changed_test_setting_rejected =
            std::string(error.what()) ==
            "Build checkpoint was created with a different test-suite setting.";
    }
    require(changed_test_setting_rejected,
            "Version 4 fingerprints should match before checking build options");
    options.run_tests = false;

    checkpoint["version"] = 5;
    checkpoint["chroot_setup_completed"] = false;
    checkpoint.erase("system_config_completed");
    checkpoint["plan_fingerprint"] = version_five_fingerprint(plan);
    {
        std::ofstream legacy_checkpoint(checkpoint_path, std::ios::trunc);
        legacy_checkpoint << checkpoint.dump(2) << '\n';
        require(static_cast<bool>(legacy_checkpoint),
                "Unable to prepare a version 5 checkpoint for migration testing");
    }

    Executor resumed_build(options);
    const bool resumed_build_succeeded = resumed_build.execute_plan(plan);
    assert(resumed_build_succeeded);

    std::ifstream result_file(rootfs / "resume-log");
    std::string result;
    result_file >> result;
    assert(result == "firstpreparedlibX11libXext");
    std::ifstream chroot_order_file(rootfs / "chroot-order");
    std::string chroot_order;
    chroot_order_file >> chroot_order;
    require(chroot_order == "chroot-setupchroot-package",
            "Chapter 7 setup should run inside ChrootRoot before the first chroot package");

    std::ifstream completed_checkpoint_file(checkpoint_path);
    completed_checkpoint_file >> checkpoint;
    assert(checkpoint["completed_nodes"] ==
           nlohmann::json::array({
               "test:first", "glfs:xorg7-lib", "test:chroot",
               "test:chroot-unprivileged"}));
    assert(checkpoint["completed_units"].empty());
    require(checkpoint["chroot_setup_completed"] == true,
            "Checkpoint v5 should persist completed Chapter 7 setup after resume");

    fs::remove_all(temp_root);
    std::cout << "Build resume test passed!\n";
    return 0;
}
