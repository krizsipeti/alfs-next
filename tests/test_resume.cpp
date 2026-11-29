#include "alfs/runner/Executor.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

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
    {
        std::ofstream fail_marker(rootfs / "fail");
        fail_marker << "fail the second node once\n";
    }

    BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.execution_order = {"test:first", "glfs:xorg7-lib"};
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
    assert(checkpoint["version"] == 4);
    assert(checkpoint["host_requirements_passed"] == true);
    assert(checkpoint["bootstrap_completed"] == true);
    assert(checkpoint["completed_nodes"] == nlohmann::json::array({"test:first"}));
    assert(checkpoint["completed_units"].size() == 2);
    assert(checkpoint["completed_units"][0]["unit_id"] == "download:list");
    assert(checkpoint["completed_units"][1]["unit_id"] == "package:libX11-1.tar.xz");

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
    catch (const std::runtime_error &)
    {
        changed_plan_rejected = true;
    }
    assert(changed_plan_rejected);

    options.run_tests = true;
    bool changed_test_setting_rejected = false;
    try
    {
        Executor mismatched_resume(options);
        mismatched_resume.execute_plan(plan);
    }
    catch (const std::runtime_error &)
    {
        changed_test_setting_rejected = true;
    }
    assert(changed_test_setting_rejected);
    options.run_tests = false;

    Executor resumed_build(options);
    const bool resumed_build_succeeded = resumed_build.execute_plan(plan);
    assert(resumed_build_succeeded);

    std::ifstream result_file(rootfs / "resume-log");
    std::string result;
    result_file >> result;
    assert(result == "firstpreparedlibX11libXext");

    std::ifstream completed_checkpoint_file(checkpoint_path);
    completed_checkpoint_file >> checkpoint;
    assert(checkpoint["completed_nodes"] ==
           nlohmann::json::array({"test:first", "glfs:xorg7-lib"}));
    assert(checkpoint["completed_units"].empty());

    fs::remove_all(temp_root);
    std::cout << "Build resume test passed!\n";
    return 0;
}
