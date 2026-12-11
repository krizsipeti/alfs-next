#include "alfs/core/OptionalFlagRules.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/runner/Executor.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

namespace
{
    /// @brief Owns and removes an isolated temporary directory used by this test.
    struct TemporaryDirectory
    {
        /// @brief Creates a unique test directory beneath the system temporary directory.
        TemporaryDirectory()
        {
            static unsigned int counter = 0;
            path = std::filesystem::temp_directory_path() /
                   ("alfs-optional-flags-" + std::to_string(++counter));
            std::filesystem::create_directories(path);
        }

        /// @brief Removes the temporary directory and all files created beneath it.
        ~TemporaryDirectory()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }

        std::filesystem::path path;
    };

    /// @brief Runs the executor in dry-run mode and captures its standard output.
    /// @param options Build options controlling the dry run.
    /// @param plan Plan to display.
    /// @return Captured standard output.
    /// @throws std::runtime_error If execution throws.
    std::string capture_dry_run(
        alfs::runner::BuildOptions options,
        const alfs::core::BuildPlan &plan)
    {
        std::ostringstream captured;
        std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
        try
        {
            alfs::runner::Executor executor(std::move(options));
            (void)executor.execute_plan(plan);
        }
        catch (...)
        {
            std::cout.rdbuf(original);
            throw;
        }
        std::cout.rdbuf(original);
        return captured.str();
    }
}

/// @brief Exercises optional flag loading, resolution, and offline executor rewriting.
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    using namespace alfs::core;
    TemporaryDirectory temporary;
    const auto shipped = OptionalFlagRules::load_from_file(
        std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "optional_flags.toml");
    BuildPlan optional_plan;
    PackageNode main_node;
    main_node.node_id = "blfs:glib2";
    main_node.steps.push_back(BuildStep{CommandRole::Configure,
                                       {"meson setup --prefix=/usr .."}, false, {}});
    main_node.steps.push_back(BuildStep{CommandRole::Build,
                                       {"meson setup embedded"}, false, {}});
    PackageNode pass_one = main_node;
    pass_one.node_id = "blfs:glib2-pass1";
    optional_plan.nodes.emplace(main_node.node_id, main_node);
    optional_plan.nodes.emplace(pass_one.node_id, pass_one);
    optional_plan.execution_order = {main_node.node_id, pass_one.node_id};
    shipped.apply(optional_plan);
    const auto &rewritten = optional_plan.nodes.at("blfs:glib2").steps[0].commands[0];
    assert(rewritten.find("-Ddocumentation=false ..") != std::string::npos);
    assert(optional_plan.nodes.at("blfs:glib2-pass1").steps[0].commands[0].find(
               "-Ddocumentation=false") != std::string::npos);

    const auto custom_path = temporary.path / "custom.toml";
    {
        std::ofstream out(custom_path);
        out << "[[rule]]\npackage='blfs:glib2'\nwhen_missing='blfs:gi-docgen'\n"
               "meson_flags=['-Ddocumentation=false']\n";
    }
    auto custom = OptionalFlagRules::load_from_file(custom_path);
    BuildPlan continuation_plan;
    PackageNode continuation_node;
    continuation_node.node_id = "blfs:glib2";
    continuation_node.steps.push_back(BuildStep{CommandRole::Configure,
        {"meson setup gi-build \\\n"
         "                --prefix=/usr \\\n"
         "                --buildtype=release"}, false, {}});
    continuation_plan.nodes.emplace(continuation_node.node_id, continuation_node);
    continuation_plan.execution_order = {continuation_node.node_id};
    custom.apply(continuation_plan);
    const auto &continued_command = continuation_plan.nodes.at("blfs:glib2").steps[0].commands[0];
    assert(continued_command ==
           "meson setup gi-build \\\n"
           "                --prefix=/usr \\\n"
           "                --buildtype=release -Ddocumentation=false");

    BuildPlan missing_docgen_plan;
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        PackageNode node;
        node.node_id = package_id;
        node.steps.push_back(BuildStep{CommandRole::Configure,
            {"meson setup .. --prefix=/usr -D introspection=disabled"}, false, {}});
        node.steps.push_back(BuildStep{CommandRole::Build,
            {"meson configure -D documentation=true && ninja"}, false, {}});
        missing_docgen_plan.nodes.emplace(package_id, std::move(node));
        missing_docgen_plan.execution_order.push_back(package_id);
    }
    custom.apply(missing_docgen_plan);
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        const auto &node = missing_docgen_plan.nodes.at(package_id);
        assert(node.steps[0].commands[0].find("-Ddocumentation=false") != std::string::npos);
        assert(node.steps[1].commands[0] ==
               "meson configure -D documentation=false && ninja");
    }

    BuildPlan present_docgen_plan;
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        PackageNode node;
        node.node_id = package_id;
        node.steps.push_back(BuildStep{CommandRole::Configure,
            {"meson setup .. --prefix=/usr -D introspection=disabled"}, false, {}});
        node.steps.push_back(BuildStep{CommandRole::Build,
            {"meson configure -D documentation=true && ninja"}, false, {}});
        present_docgen_plan.nodes.emplace(package_id, std::move(node));
        present_docgen_plan.execution_order.push_back(package_id);
    }
    present_docgen_plan.execution_order.push_back("blfs:gi-docgen");
    custom.apply(present_docgen_plan);
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        assert(present_docgen_plan.nodes.at(package_id).steps[1].commands[0] ==
               "meson configure -D documentation=true && ninja");
    }

    optional_plan.execution_order.push_back("blfs:gi-docgen");
    optional_plan.nodes.at("blfs:glib2").steps[0].commands[0] = "meson setup build";
    custom.apply(optional_plan);
    assert(optional_plan.nodes.at("blfs:glib2").steps[0].commands[0].find(
               "-Ddocumentation=false") == std::string::npos);

    const auto cycle_rules = temporary.path / "cycle.toml";
    auto resolve_with_target = [&](const std::string &configure_target)
    {
        {
            std::ofstream out(cycle_rules);
            out << "[[break]]\ntarget='lfs:target'\nbefore='lfs:before'\n"
                   "pass1_id='lfs:before-pass1'\nmeson_flags=['-Dcycle-test=true']\n"
                << "configure_target='" << configure_target << "'\n";
        }
        PackageNode base;
        base.node_id = "lfs:base";
        base.xml_id = "base";
        base.book = BookSource::LFS;
        base.auto_schedule = true;
        base.buildable = true;
        base.steps = {{CommandRole::Build, {"true"}, false, {}}};
        PackageNode target;
        target.node_id = "lfs:target";
        target.xml_id = "target";
        target.dependencies.required = {"before"};
        target.steps.push_back(BuildStep{CommandRole::Configure,
                                         {"meson setup target"}, false, {}});
        PackageNode before;
        before.node_id = "lfs:before";
        before.xml_id = "before";
        before.dependencies.required = {"target"};
        before.steps.push_back(BuildStep{CommandRole::Configure,
                                         {"meson setup primary", "meson setup embedded"}, false, {}});
        DistroConfig config;
        config.selected_packages = {"lfs:target"};
        alfs::parser::DependencyResolver resolver;
        resolver.load_cycle_breakers(cycle_rules);
        return resolver.resolve({base, target, before}, config);
    };
    const auto primary_plan = resolve_with_target("primary");
    const auto &primary_commands = primary_plan.nodes.at("lfs:before-pass1").steps[0].commands;
    assert(primary_commands[0].find("-Dcycle-test=true") != std::string::npos);
    assert(primary_commands[1].find("-Dcycle-test=true") == std::string::npos);
    const auto all_plan = resolve_with_target("all");
    const auto &all_commands = all_plan.nodes.at("lfs:before-pass1").steps[0].commands;
    assert(all_commands[0].find("-Dcycle-test=true") != std::string::npos);
    assert(all_commands[1].find("-Dcycle-test=true") != std::string::npos);

    BuildPlan executor_plan;
    executor_plan.host_requirements_book = "lfs";
    executor_plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    PackageNode chroot_node;
    chroot_node.node_id = "blfs:meson-cmake-demo";
    chroot_node.context = ExecContext::ChrootRoot;
    chroot_node.steps.push_back(BuildStep{CommandRole::Build,
        {"meson setup build --prefix=/usr",
         "meson setup already --wrap-mode=default",
         "meson configure -Dintrospection=enabled",
         "cmake -B build -G Ninja",
         "cmake --build build && cmake --install build",
         "echo cmake_minimum_required"}, false, {}});
    PackageNode host_node;
    host_node.node_id = "lfs:host-meson";
    host_node.context = ExecContext::HostCrossUser;
    host_node.steps.push_back(BuildStep{CommandRole::Build,
                                       {"meson setup host-build"}, false, {}});
    executor_plan.nodes.emplace(chroot_node.node_id, chroot_node);
    executor_plan.nodes.emplace(host_node.node_id, host_node);
    executor_plan.execution_order = {chroot_node.node_id, host_node.node_id};
    alfs::runner::BuildOptions options;
    options.dry_run = true;
    options.skip_setup = true;
    options.no_export = true;
    options.rootfs_dir = temporary.path / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = temporary.path / "logs";
    options.output_file = temporary.path / "rootfs.tar.zst";
    const std::string output = capture_dry_run(options, executor_plan);
    assert(output.find("meson setup --wrap-mode=nodownload build --prefix=/usr") != std::string::npos);
    assert(output.find("meson setup already --wrap-mode=default --wrap-mode=nodownload") == std::string::npos);
    assert(output.find("meson configure -Dintrospection=enabled --wrap-mode=nodownload") == std::string::npos);
    assert(output.find("cmake -DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -G Ninja") != std::string::npos ||
           output.find("cmake -B build -G Ninja -DFETCHCONTENT_FULLY_DISCONNECTED=ON") != std::string::npos);
    assert(output.find("cmake --build build -DFETCHCONTENT_FULLY_DISCONNECTED=ON") == std::string::npos);
    assert(output.find("cmake_minimum_required -DFETCHCONTENT_FULLY_DISCONNECTED=ON") == std::string::npos);
    assert(output.find("meson setup host-build --wrap-mode=nodownload") == std::string::npos);
    return 0;
}
