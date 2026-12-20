#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/OptionalFlagRules.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/Optimization.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Owns and removes an isolated temporary directory used by this test.
struct TemporaryDirectory
{
    /// @brief Creates a unique test directory beneath the system temporary directory.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-optional-flags");
        std::filesystem::create_directories(path);
    }

    /// @brief Removes the temporary directory and all files created beneath it.
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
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
std::string capture_dry_run(alfs::runner::BuildOptions options, const alfs::core::BuildPlan &plan)
{
    const std::ostringstream captured;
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
} // namespace

/// @brief Exercises optional flag loading, resolution, and offline executor rewriting.
/// @return Zero when all assertions pass.
/// @throws std::runtime_error If a check fails.
int main()
{
    using namespace alfs::core;
    const TemporaryDirectory temporary;
    const auto shipped = OptionalFlagRules::load_from_file(std::filesystem::path(ALFS_SOURCE_DIR) /
                                                           "rules" / "optional_flags.toml");
    require(std::ranges::any_of(shipped.required_dependencies(),
                                [](const RequiredDependencyRule &rule)
                                {
                                    return rule.package == "blfs:libass" &&
                                           rule.dependency == "harfbuzz" && !rule.reason.empty();
                                }),
            "the shipped rules require harfbuzz for libass, with a reason");
    require(std::ranges::any_of(
                shipped.required_dependencies(), [](const RequiredDependencyRule &rule)
                { return rule.package == "blfs:docbook-xsl" && rule.dependency == "libxml2"; }),
            "the shipped rules require libxml2 for docbook-xsl");

    alfs::runner::BuildOptions optimization_options;
    optimization_options.cflags = "-O3 -pipe -march=native";
    optimization_options.opt_blacklist_path =
        std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "opt_blacklist.toml";
    const alfs::runner::OptimizationPolicy optimization_policy(optimization_options);
    PackageNode openssl_node;
    openssl_node.node_id = "mlfs:ch-system-openssl";
    openssl_node.xml_id = "ch-system-openssl";
    openssl_node.context = ExecContext::ChrootRoot;
    require(!optimization_policy.apply(openssl_node).has_value(),
            "a blacklisted package gets no optimization flags");

    {
        const auto incomplete_path = temporary.path / "incomplete-require.toml";
        std::ofstream(incomplete_path) << "[[require]]\npackage = \"blfs:libass\"\n";
        bool rejected = false;
        try
        {
            (void)OptionalFlagRules::load_from_file(incomplete_path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        require(rejected, "a [[require]] rule without a dependency is rejected");
    }
    BuildPlan optional_plan;
    PackageNode main_node;
    main_node.node_id = "blfs:glib2";
    main_node.steps.push_back(BuildStep{.role = CommandRole::Configure,
                                        .commands = {"meson setup --prefix=/usr .."},
                                        .allow_failure = false,
                                        .resume_unit = {}});
    main_node.steps.push_back(BuildStep{.role = CommandRole::Build,
                                        .commands = {"meson setup embedded"},
                                        .allow_failure = false,
                                        .resume_unit = {}});
    PackageNode pass_one = main_node;
    pass_one.node_id = "blfs:glib2-pass1";
    optional_plan.nodes.emplace(main_node.node_id, main_node);
    optional_plan.nodes.emplace(pass_one.node_id, pass_one);
    optional_plan.execution_order = {main_node.node_id, pass_one.node_id};
    shipped.apply(optional_plan);
    const auto &rewritten = optional_plan.nodes.at("blfs:glib2").steps[0].commands[0];
    require(rewritten == "meson setup --prefix=/usr -Ddocumentation=false ..",
            "an absent optional package turns its configure flag off");
    require(optional_plan.nodes.at("blfs:glib2-pass1")
                    .steps[0]
                    .commands[0]
                    .find("-Ddocumentation=false") != std::string::npos,
            "the pass of the same package gets the flag too");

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
    continuation_node.steps.push_back(BuildStep{.role = CommandRole::Configure,
                                                .commands = {"meson setup gi-build \\\n"
                                                             "                --prefix=/usr \\\n"
                                                             "                --buildtype=release"},
                                                .allow_failure = false,
                                                .resume_unit = {}});
    continuation_plan.nodes.emplace(continuation_node.node_id, continuation_node);
    continuation_plan.execution_order = {continuation_node.node_id};
    custom.apply(continuation_plan);
    const auto &continued_command = continuation_plan.nodes.at("blfs:glib2").steps[0].commands[0];
    require(continued_command == "meson setup gi-build \\\n"
                                 "                --prefix=/usr \\\n"
                                 "                --buildtype=release -Ddocumentation=false",
            "the flag is added to the end of a continued command");

    BuildPlan missing_docgen_plan;
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        PackageNode node;
        node.node_id = package_id;
        node.steps.push_back(
            BuildStep{.role = CommandRole::Configure,
                      .commands = {"meson setup .. --prefix=/usr -D introspection=disabled"},
                      .allow_failure = false,
                      .resume_unit = {}});
        node.steps.push_back(
            BuildStep{.role = CommandRole::Build,
                      .commands = {"meson configure -D documentation=true && ninja"},
                      .allow_failure = false,
                      .resume_unit = {}});
        missing_docgen_plan.nodes.emplace(package_id, std::move(node));
        missing_docgen_plan.execution_order.push_back(package_id);
    }
    custom.apply(missing_docgen_plan);
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        const auto &node = missing_docgen_plan.nodes.at(package_id);
        require(node.steps[0].commands[0].find("-Ddocumentation=false") != std::string::npos,
                "an absent docs generator turns documentation off at setup");
        require(node.steps[1].commands[0] == "meson configure -D documentation=false && ninja",
                "a later meson configure switches documentation off too");
    }

    BuildPlan present_docgen_plan;
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        PackageNode node;
        node.node_id = package_id;
        node.steps.push_back(
            BuildStep{.role = CommandRole::Configure,
                      .commands = {"meson setup .. --prefix=/usr -D introspection=disabled"},
                      .allow_failure = false,
                      .resume_unit = {}});
        node.steps.push_back(
            BuildStep{.role = CommandRole::Build,
                      .commands = {"meson configure -D documentation=true && ninja"},
                      .allow_failure = false,
                      .resume_unit = {}});
        present_docgen_plan.nodes.emplace(package_id, std::move(node));
        present_docgen_plan.execution_order.push_back(package_id);
    }
    present_docgen_plan.execution_order.emplace_back("blfs:gi-docgen");
    custom.apply(present_docgen_plan);
    for (const std::string package_id : {"blfs:glib2", "blfs:glib2-pass1"})
    {
        require(present_docgen_plan.nodes.at(package_id).steps[1].commands[0] ==
                    "meson configure -D documentation=true && ninja",
                "a present docs generator keeps documentation on");
    }

    optional_plan.execution_order.emplace_back("blfs:gi-docgen");
    optional_plan.nodes.at("blfs:glib2").steps[0].commands[0] = "meson setup build";
    custom.apply(optional_plan);
    require(
        optional_plan.nodes.at("blfs:glib2").steps[0].commands[0].find("-Ddocumentation=false") ==
            std::string::npos,
        "a planned optional package adds no flag");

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
        target.steps.push_back(BuildStep{.role = CommandRole::Configure,
                                         .commands = {"meson setup target"},
                                         .allow_failure = false,
                                         .resume_unit = {}});
        PackageNode before;
        before.node_id = "lfs:before";
        before.xml_id = "before";
        before.dependencies.required = {"target"};
        before.steps.push_back(
            BuildStep{.role = CommandRole::Configure,
                      .commands = {"meson setup primary", "meson setup embedded"},
                      .allow_failure = false,
                      .resume_unit = {}});
        DistroConfig config;
        config.selected_packages = {"lfs:target"};
        alfs::parser::DependencyResolver resolver;
        resolver.load_cycle_breakers(cycle_rules);
        return resolver.resolve({base, target, before}, config);
    };
    const auto primary_plan = resolve_with_target("primary");
    const auto &primary_commands = primary_plan.nodes.at("lfs:before-pass1").steps[0].commands;
    require(primary_commands[0].find("-Dcycle-test=true") != std::string::npos,
            "the primary target applies the rule to the first command only");
    require(primary_commands[1].find("-Dcycle-test=true") == std::string::npos,
            "the primary target leaves the later command alone");
    const auto all_plan = resolve_with_target("all");
    const auto &all_commands = all_plan.nodes.at("lfs:before-pass1").steps[0].commands;
    require(all_commands[0].find("-Dcycle-test=true") != std::string::npos,
            "the all target applies the rule to the first command");
    require(all_commands[1].find("-Dcycle-test=true") != std::string::npos,
            "the all target applies the rule to every command");

    BuildPlan executor_plan;
    executor_plan.host_requirements_book = "lfs";
    executor_plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    PackageNode chroot_node;
    chroot_node.node_id = "blfs:meson-cmake-demo";
    chroot_node.context = ExecContext::ChrootRoot;
    // The heredoc command is one literal split over two lines, not a missing comma.
    // NOLINTBEGIN(bugprone-suspicious-missing-comma)
    chroot_node.steps.push_back(BuildStep{
        .role = CommandRole::Build,
        .commands = {"meson setup build --prefix=/usr", "meson setup already --wrap-mode=default",
                     "meson configure -Dintrospection=enabled", "cmake -B build -G Ninja",
                     "cmake --build build && cmake --install build", "echo cmake_minimum_required",
                     "cmake --preset release", "cmake -DMODE=x -P setup.cmake",
                     "cmake --workflow --preset ci", "which cmake && echo has-cmake",
                     "command -v cmake >/dev/null",
                     "# cmake -B commented\necho 'meson setup quoted' \"cmake -B quoted\"",
                     "cat > notes << 'EOF-1'\ncmake -B in-heredoc\nmeson setup in-heredoc\nEOF-1\n"
                     "CC=gcc cmake -B after-heredoc"},
        .allow_failure = false,
        .resume_unit = {}});
    // NOLINTEND(bugprone-suspicious-missing-comma)
    PackageNode host_node;
    host_node.node_id = "lfs:host-meson";
    host_node.context = ExecContext::HostCrossUser;
    host_node.steps.push_back(BuildStep{.role = CommandRole::Build,
                                        .commands = {"meson setup host-build"},
                                        .allow_failure = false,
                                        .resume_unit = {}});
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
    options.test_level = "all"; // only the offline flags here; test switches are tested elsewhere
    const std::string output = capture_dry_run(options, executor_plan);
    require(output.find("meson setup --wrap-mode=nodownload build --prefix=/usr") !=
                std::string::npos,
            "meson setup gets --wrap-mode=nodownload");
    require(output.find("meson setup already --wrap-mode=default --wrap-mode=nodownload") ==
                std::string::npos,
            "a meson setup that sets its own wrap mode is left alone");
    require(output.find("meson configure -Dintrospection=enabled --wrap-mode=nodownload") ==
                std::string::npos,
            "meson configure gets no offline flag");
    require(output.find("cmake -DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -G Ninja") !=
                    std::string::npos ||
                output.find("cmake -B build -G Ninja -DFETCHCONTENT_FULLY_DISCONNECTED=ON") !=
                    std::string::npos,
            "a configuring cmake call gets FETCHCONTENT_FULLY_DISCONNECTED");
    require(output.find("cmake --build build -DFETCHCONTENT_FULLY_DISCONNECTED=ON") ==
                std::string::npos,
            "cmake --build gets no offline flag");
    require(output.find("cmake_minimum_required -DFETCHCONTENT_FULLY_DISCONNECTED=ON") ==
                std::string::npos,
            "a word starting with cmake gets no offline flag");
    require(output.find("meson setup host-build --wrap-mode=nodownload") == std::string::npos,
            "a host-context meson setup gets no offline flag");
    // `cmake --preset` configures; script and workflow modes do not.
    require(output.find("cmake -DFETCHCONTENT_FULLY_DISCONNECTED=ON --preset release") !=
                std::string::npos,
            "cmake --preset configures and gets the flag");
    require(output.find("-DFETCHCONTENT_FULLY_DISCONNECTED=ON -DMODE=x -P") == std::string::npos,
            "cmake -P runs a script and gets no flag");
    // Only commands run as commands get the flags: not `which cmake`, a bare
    // `cmake`, comments, quotes, or here-document bodies.
    require(output.find("which cmake && echo has-cmake") != std::string::npos,
            "which cmake stays as written");
    require(output.find("command -v cmake >/dev/null") != std::string::npos,
            "command -v cmake stays as written");
    require(output.find("# cmake -B commented") != std::string::npos,
            "a commented cmake call stays as written");
    require(output.find("'meson setup quoted' \"cmake -B quoted\"") != std::string::npos,
            "quoted meson and cmake calls stay as written");
    require(output.find("cmake -B in-heredoc\nmeson setup in-heredoc\n") != std::string::npos,
            "a here-document body stays as written");
    require(output.find("CC=gcc cmake -DFETCHCONTENT_FULLY_DISCONNECTED=ON -B after-heredoc") !=
                std::string::npos,
            "the cmake call after a here-document gets the flag");
    require(output.find("-DFETCHCONTENT_FULLY_DISCONNECTED=ON --workflow") == std::string::npos,
            "cmake --workflow gets no flag");

    // The shared mode rule, as the optional-flag rules see it.
    using alfs::core::find_cmake_configure_invocation;
    using alfs::core::is_cmake_configure_call;
    for (const std::string_view call :
         {"cmake --build b", "cmake --install b --prefix /x", "cmake --open b", "cmake --workflow",
          "cmake --find-package -DNAME=Z", "cmake --list-presets=all", "cmake --version",
          "cmake --help", "cmake --help-command add_library", "cmake -E make_directory d",
          "cmake -DX=1 -P s.cmake", "cmake \\\n  -E echo"})
    {
        require(!is_cmake_configure_call(call, 5),
                "a non-configuring cmake mode is no configure call");
        require(find_cmake_configure_invocation(call) == std::string_view::npos,
                "a non-configuring cmake mode has no configure invocation");
    }
    for (const std::string_view call :
         {"cmake ..", "cmake --preset default", "cmake -S . -B build -G Ninja",
          "cmake -B b; cmake --build b", "cmake -LAH ..", "cmake -DOPT=--build .."})
    {
        require(is_cmake_configure_call(call, 5), "a configuring cmake call is recognized");
        require(find_cmake_configure_invocation(call) == 0,
                "a configuring cmake call starts at the beginning");
    }
    require(find_cmake_configure_invocation("cmake --build b && cmake -B c") == 19,
            "the configure call after cmake --build is found");
    for (const std::string_view call :
         {"which cmake && echo ok", "command -v cmake", "cmake", "cmake && make", "# cmake ..",
          "echo \"cmake ..\"", "cat << EOF\ncmake ..\nEOF"})
    {
        require(find_cmake_configure_invocation(call) == std::string_view::npos,
                "which, command -v, a bare cmake, comments, quotes, and here-document bodies are "
                "no configure call");
    }
    require(find_cmake_configure_invocation("CFLAGS=\"-O2 -g\" cmake ..") == 16,
            "the configure call after an assignment prefix is found");

    // A rule with cmake flags only: a ./configure in the same block (a bundled
    // library) neither blocks the cmake flags nor counts as the primary call.
    {
        const auto cmake_only_path = temporary.path / "cmake-only.toml";
        {
            std::ofstream out(cmake_only_path);
            out << "[[rule]]\npackage='blfs:mixed'\nwhen_missing='blfs:absent'\n"
                   "cmake_flags=['-DWITH_DOCS=OFF']\n";
        }
        BuildPlan mixed_plan;
        PackageNode mixed;
        mixed.node_id = "blfs:mixed";
        mixed.steps.push_back(BuildStep{.role = CommandRole::Configure,
                                        .commands = {"(cd bundled && ./configure --prefix=/usr)\n"
                                                     "cmake -B build -DCMAKE_INSTALL_PREFIX=/usr"},
                                        .allow_failure = false,
                                        .resume_unit = {}});
        mixed_plan.nodes.emplace(mixed.node_id, mixed);
        mixed_plan.execution_order = {mixed.node_id};
        OptionalFlagRules::load_from_file(cmake_only_path).apply(mixed_plan);
        const std::string &mixed_command = mixed_plan.nodes.at("blfs:mixed").steps[0].commands[0];
        require(mixed_command.find("-DWITH_DOCS=OFF") != std::string::npos,
                "a cmake-only rule applies to the cmake call");
        require(mixed_command.find("./configure --prefix=/usr)") != std::string::npos,
                "the bundled ./configure is left alone");
    }

    // Grouped pages: no single archive is unpacked for them, and their
    // network download step is replaced by offline staging of the
    // already verified member archives.
    {
        BuildPlan group_plan = executor_plan;
        PackageNode group;
        group.node_id = "blfs:kf6-frameworks";
        group.xml_id = "kf6-frameworks";
        group.name = "KDE Frameworks";
        group.artifacts = {
            {"https://dl.example.org/attica-6.1.tar.xz", "attica-6.1.tar.xz", "", "", false},
            {"https://dl.example.org/kconfig-6.1.tar.xz", "kconfig-6.1.tar.xz", "", "", false}};
        group.steps = {{CommandRole::Build,
                        {"mkdir kf6 &&\ncd kf6 &&\ngrep -v '^#' ../list | wget -i- -c -B "
                         "https://dl.example.org/"},
                        false,
                        "download:0"},
                       {CommandRole::Build,
                        {"while read -r line; do tar -xf x; done <<'ALFS_GROUP_MEMBER'\nm "
                         "attica-6.1.tar.xz\nALFS_GROUP_MEMBER"},
                        false,
                        "package:attica-6.1.tar.xz"}};
        group_plan.nodes.emplace(group.node_id, group);
        group_plan.execution_order = {group.node_id};
        const std::string group_output = capture_dry_run(options, group_plan);
        require(group_output.find("[DRY-RUN EXTRACT]") == std::string::npos,
                "a grouped recipe is not extracted automatically");
        require(group_output.find("wget") == std::string::npos,
                "a grouped recipe downloads nothing");
        require(group_output.find("for _alfs_src in 'attica-6.1.tar.xz' 'kconfig-6.1.tar.xz'") !=
                    std::string::npos,
                "the grouped recipe's loop names its archives");
    }

    {
        PackageNode base;
        base.node_id = "lfs:base";
        base.xml_id = "base";
        base.book = BookSource::LFS;
        base.auto_schedule = true;
        base.buildable = true;
        base.steps = {{CommandRole::Build, {"true"}, false, {}}};

        PackageNode xorg_env;
        xorg_env.node_id = "blfs:xorg-env";
        xorg_env.xml_id = "xorg-env";
        xorg_env.book = BookSource::BLFS;
        xorg_env.buildable = true;
        xorg_env.steps = {
            {CommandRole::Build, {"export XORG_PREFIX=\"/usr\""}, false, {}},
            {CommandRole::Build,
             {"cat > /etc/profile.d/xorg.sh << \"EOF\"\nXORG_PREFIX=\"/usr\"\nEOF"},
             false,
             {}},
            {CommandRole::Build,
             {"cat > /etc/sudoers.d/xorg << \"EOF\"\nDefaults env_keep += XORG_PREFIX\nEOF"},
             false,
             {}}};

        PackageNode libevdev;
        libevdev.node_id = "blfs:libevdev";
        libevdev.xml_id = "libevdev";
        libevdev.book = BookSource::BLFS;
        libevdev.buildable = true;
        libevdev.steps = {
            {CommandRole::Build, {"meson setup builddir --prefix=$XORG_CONFIG"}, false, {}}};

        DistroConfig config;
        config.profile = "blfs-lfs";
        config.selected_packages = {"blfs:libevdev"};

        const alfs::parser::DependencyResolver resolver;
        const auto resolved_plan = resolver.resolve({base, xorg_env, libevdev}, config);

        require(resolved_plan.nodes.count("blfs:xorg-env") == 1,
                "the [[require]] dependency is scheduled");
        const auto &order = resolved_plan.execution_order;
        const auto xorg_it = std::ranges::find(order, "blfs:xorg-env");
        const auto libevdev_it = std::ranges::find(order, "blfs:libevdev");
        require(xorg_it != order.end(), "the required package is in the plan order");
        require(libevdev_it != order.end(), "the requiring package is in the plan order");
        require(xorg_it < libevdev_it, "the required package comes first");

        const auto &libevdev_node = resolved_plan.nodes.at("blfs:libevdev");
        const auto &resolved_dependencies = libevdev_node.resolved_dependencies;
        require(std::ranges::find(resolved_dependencies, "blfs:xorg-env") !=
                    resolved_dependencies.end(),
                "the required package is a resolved dependency");

        const auto &resolved_xorg_env = resolved_plan.nodes.at("blfs:xorg-env");
        bool found_sudoers_write = false;
        for (const auto &step : resolved_xorg_env.steps)
        {
            for (std::size_t command_index = 0; command_index < step.commands.size();
                 ++command_index)
            {
                if (step.commands[command_index].find("/etc/sudoers.d/") != std::string::npos)
                {
                    require(command_index > 0, "the sudoers write is not the first command");
                    require(step.commands[command_index - 1] == "mkdir -p /etc/sudoers.d",
                            "the sudoers directory is created before the write");
                    found_sudoers_write = true;
                }
            }
        }
        require(found_sudoers_write, "xorg-env writes to /etc/sudoers.d");

        // Even when blfs:sudo is selected, blfs:xorg-env may run before it.
        alfs::core::PackageNode sudo_node;
        sudo_node.node_id = "blfs:sudo";
        sudo_node.xml_id = "sudo";
        sudo_node.book = alfs::core::BookSource::BLFS;
        sudo_node.steps = {alfs::core::BuildStep{.role = alfs::core::CommandRole::Build,
                                                 .commands = {"make install"},
                                                 .allow_failure = false,
                                                 .resume_unit = ""}};
        config.selected_packages.emplace_back("blfs:sudo");
        const auto plan_with_sudo = resolver.resolve({base, xorg_env, libevdev, sudo_node}, config);
        const auto &xorg_with_sudo = plan_with_sudo.nodes.at("blfs:xorg-env");
        require(xorg_with_sudo.steps.back().commands.front() == "mkdir -p /etc/sudoers.d",
                "with sudo planned, the sudoers directory is created at the end of xorg-env");
    }

    {
        const TemporaryDirectory exec_temp;
        const std::filesystem::path rootfs = exec_temp.path / "rootfs";
        const std::filesystem::path sources = rootfs / "sources";
        const std::filesystem::path logs = exec_temp.path / "logs";
        std::filesystem::create_directories(sources);
        std::filesystem::create_directories(logs / "packages");
        std::filesystem::create_directories(logs / "manifests");

        const std::filesystem::path shim_dir = exec_temp.path / "bin";
        std::filesystem::create_directories(shim_dir);
        const std::filesystem::path shim_path = shim_dir / "bwrap";
        const std::filesystem::path args_log = exec_temp.path / "bwrap-args.txt";
        {
            std::ofstream shim(shim_path);
            shim << "#!/bin/sh\n"
                 << R"(printf '%s\n' "===ARGS===" >> ")" << args_log.string() << "\"\n"
                 << R"(for arg in "$@"; do printf '%s\n' "$arg" >> ")" << args_log.string()
                 << "\"; done\n"
                 << "if [ \"${ALFS_TEST_SHIM_EXEC:-0}\" = \"1\" ]; then\n"
                 << "  while [ $# -gt 0 ]; do\n"
                 << "    if [ \"$1\" = \"--\" ]; then\n"
                 << "      shift\n"
                 << "      exec \"$@\"\n"
                 << "    fi\n"
                 << "    shift\n"
                 << "  done\n"
                 << "fi\n"
                 << "exit 0\n";
        }
        std::filesystem::permissions(
            shim_path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                           std::filesystem::perms::owner_exec | std::filesystem::perms::group_read |
                           std::filesystem::perms::group_exec |
                           std::filesystem::perms::others_read |
                           std::filesystem::perms::others_exec);

        const char *original_path = std::getenv("PATH");
        const std::string original_path_value = original_path ? original_path : "";
        setenv("PATH",
               (shim_dir.string() + (original_path_value.empty() ? "" : ":" + original_path_value))
                   .c_str(),
               1);
        // The bundled Bubblewrap would win over PATH; point the sandbox at the shim.
        setenv("ALFS_BWRAP", shim_path.c_str(), 1);

        // 2a: Multi-step package execution preserves export across steps.
        // Resumable mode (has resume units): steps run as separate invocations and
        // require env-state persistence wrapping.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:xorg-env";
            node.context = ExecContext::HostCrossUser;
            node.steps = {
                {CommandRole::Build, {"export XORG_PREFIX=\"/usr\""}, false, "env:1"},
                {CommandRole::Build, {R"(test "$XORG_PREFIX" = "/usr")"}, false, "env:2"}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs;
            exec_options.output_file = exec_temp.path / "rootfs.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(success, "a resumable package keeps its exports across steps");

            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                require(entry.path().filename().string().find(".alfs-env-") == std::string::npos,
                        "no env state file is left after the package");
            }
        }

        // 2a (single-session): no resume units means one continuous shell session;
        // exports and working directory must persist across steps without wrapping.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            const std::string cd_dir = (exec_temp.path / "cd-persist").string();
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:single-session-env";
            node.context = ExecContext::HostCrossUser;
            node.steps = {
                {CommandRole::Build,
                 {"mkdir -p " + cd_dir + " && cd " + cd_dir + " && export XORG_PREFIX=\"/usr\""},
                 false,
                 ""},
                {CommandRole::Build,
                 {"test \"$XORG_PREFIX\" = \"/usr\" && test \"$(pwd)\" = \"" + cd_dir + "\""},
                 false,
                 ""}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs-single-session";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs-single-session.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(success, "a single-session package keeps its exports across steps");

            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                require(entry.path().filename().string().find(".alfs-env-") == std::string::npos,
                        "no env state file is left after the single-session package");
            }
        }

        // 2b: Chroot Build steps source /etc/profile.d/*.sh and persist env.
        // Resumable mode: env-state persistence wrapping is required.
        setenv("ALFS_TEST_SHIM_EXEC", "0", 1);
        std::filesystem::remove(args_log);
        {
            BuildPlan chroot_plan;
            chroot_plan.host_requirements_book = "lfs";
            chroot_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:profiled-consumer";
            node.context = ExecContext::ChrootRoot;
            node.steps = {{CommandRole::Build, {"echo step-one"}, false, "build:1"},
                          {CommandRole::Build, {"echo step-two"}, false, "build:2"}};
            chroot_plan.nodes.emplace(node.node_id, node);
            chroot_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs2";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs2.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(chroot_plan);
            require(success, "a resumable chroot package builds");

            const std::ifstream in(args_log);
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const std::string captured = buffer.str();
            require(
                captured.find("for _alfs_prof in /etc/profile.d/*.sh; do [ -r \"$_alfs_prof\" ] "
                              "&& . \"$_alfs_prof\"; done") != std::string::npos,
                "chroot steps source the profile.d scripts");
            require(captured.find("_alfs_env_state=") != std::string::npos,
                    "resumable chroot steps save the env state");
            require(captured.find("while IFS= read -r _alfs_line") != std::string::npos,
                    "resumable chroot steps restore the env state");
            require(captured.find("echo step-one") != std::string::npos, "the first step runs");
            require(captured.find("echo step-two") != std::string::npos, "the second step runs");
        }

        // 2b (single-session): profile.d sourcing remains active, but no
        // per-step env-state subshell wrapping is used for a continuous session.
        setenv("ALFS_TEST_SHIM_EXEC", "0", 1);
        std::filesystem::remove(args_log);
        {
            BuildPlan chroot_plan;
            chroot_plan.host_requirements_book = "lfs";
            chroot_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:profiled-consumer-single";
            node.context = ExecContext::ChrootRoot;
            node.steps = {{CommandRole::Build, {"echo step-one"}, false, ""},
                          {CommandRole::Build, {"echo step-two"}, false, ""}};
            chroot_plan.nodes.emplace(node.node_id, node);
            chroot_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs2-single-session";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs2-single-session.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(chroot_plan);
            require(success, "a single-session chroot package builds");

            const std::ifstream in(args_log);
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const std::string captured = buffer.str();
            require(
                captured.find("for _alfs_prof in /etc/profile.d/*.sh; do [ -r \"$_alfs_prof\" ] "
                              "&& . \"$_alfs_prof\"; done") != std::string::npos,
                "single-session chroot steps source the profile.d scripts");
            require(captured.find("_alfs_env_state=") == std::string::npos,
                    "a single session saves no env state");
            require(captured.find("while IFS= read -r _alfs_line") == std::string::npos,
                    "a single session restores no env state");
            require(captured.find("echo step-one") != std::string::npos,
                    "the first step runs in the single session");
            require(captured.find("echo step-two") != std::string::npos,
                    "the second step runs in the single session");
        }

        // Created only if an allow_failure step keeps running after `false`.
        const std::filesystem::path af_marker = exec_temp.path / "af-ran-after-false";
        std::filesystem::remove(af_marker); // left over by an aborted earlier run
        // 2c: allow_failure step exports before failing; next step sees the value.
        // Resumable mode (separate step invocations).
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:allow-failure-env";
            node.context = ExecContext::HostCrossUser;
            node.steps = {
                {CommandRole::Build,
                 {"export XORG_PREFIX=\"/usr\"\nfalse\ntouch " + af_marker.string()},
                 true,
                 "env:1"},
                {CommandRole::Build, {R"(test "$XORG_PREFIX" = "/usr")"}, false, "env:2"}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs3";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs3.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(success, "a resumable package with a failing allow_failure step builds");
            // The tolerated step stops at its first failure (regression: `|| true`
            // used to disable the subshell's `set -e`).
            require(!std::filesystem::exists(af_marker),
                    "the tolerated step stops at its first failure");

            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                require(entry.path().filename().string().find(".alfs-env-") == std::string::npos,
                        "no env state file is left after the tolerated failure");
            }
        }

        // 2c (single-session): allow_failure in a continuous shell session still
        // preserves exports for later steps in the same package script.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:allow-failure-env-single";
            node.context = ExecContext::HostCrossUser;
            node.steps = {{CommandRole::Build,
                           {"export XORG_PREFIX=\"/usr\"\nfalse\ntouch " + af_marker.string()},
                           true,
                           ""},
                          {CommandRole::Build, {R"(test "$XORG_PREFIX" = "/usr")"}, false, ""}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs3-single-session";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs3-single-session.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(success, "a single-session package with a failing allow_failure step builds");
            // The tolerated step stops at its first failure (regression: `|| true`
            // used to disable the subshell's `set -e`).
            require(!std::filesystem::exists(af_marker),
                    "the tolerated step stops at its first failure in a single session");

            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                require(entry.path().filename().string().find(".alfs-env-") == std::string::npos,
                        "no env state file is left after the single-session tolerated failure");
            }
        }

        // 2c (stop): a stop request ends a running allow_failure step, fails the
        // package instead of tolerating it, and runs no further step.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            const std::filesystem::path stop_marker = exec_temp.path / "ran-after-stop";
            std::filesystem::remove(stop_marker);
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:allow-failure-stop";
            node.context = ExecContext::HostCrossUser;
            node.steps = {{CommandRole::Build, {"sleep 20.6181"}, true, "stop:1"},
                          {CommandRole::Build, {"touch " + stop_marker.string()}, false, "stop:2"}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs3-stop";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs3-stop.tar.zst";

            alfs::runner::reset_build_control();
            std::thread stopper(
                []
                {
                    // Stop once the long step really runs (its marker number is in
                    // a command line), not after a guessed delay.
                    const auto deadline =
                        std::chrono::steady_clock::now() + std::chrono::seconds(10);
                    while (!alfs::test::process_running_with("20.6181") &&
                           std::chrono::steady_clock::now() < deadline)
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    alfs::runner::request_build_stop();
                });
            const auto started = std::chrono::steady_clock::now();
            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            const auto elapsed = std::chrono::steady_clock::now() - started;
            stopper.join();
            alfs::runner::reset_build_control();
            require(!success, "a stop request fails the package");
            require(elapsed < std::chrono::seconds(10), "the stop ends the running step quickly");
            require(!std::filesystem::exists(stop_marker), "no step runs after the stop");
            // The interrupted unit must not be recorded as done, or --resume skips it.
            std::ifstream checkpoint_file(exec_options.log_dir / "build-state.json");
            const nlohmann::json checkpoint = nlohmann::json::parse(checkpoint_file);
            const nlohmann::json &package = checkpoint.at("packages").at(node.node_id);
            require(package.at("status") == "failed", "the stopped package is recorded as failed");
            require(package.at("units").at("stop:1").at("status") == "failed",
                    "the interrupted unit is recorded as failed");
        }

        // 2d: a failed resumable package keeps its env state file, so --resume
        // still sees what the completed units exported. Resumable mode.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:must-fail";
            node.context = ExecContext::HostCrossUser;
            node.steps = {{CommandRole::Build, {"export LEAKED=\"yes\""}, false, "fail:1"},
                          {CommandRole::Build, {"false"}, false, "fail:2"}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs4";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs4.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(!success, "the failing resumable package fails");

            bool kept = false;
            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                if (entry.path().filename().string().find(".alfs-env-") != std::string::npos)
                {
                    std::ifstream state(entry.path());
                    const std::string text((std::istreambuf_iterator<char>(state)), {});
                    kept = text.find("LEAKED=\"yes\"") != std::string::npos;
                    std::filesystem::remove(entry.path());
                }
            }
            require(kept, "a failed resumable package keeps its env state file");
        }

        // 2d (single-session): a failed continuous package script also leaves no
        // temporary env state files behind.
        setenv("ALFS_TEST_SHIM_EXEC", "1", 1);
        {
            BuildPlan exec_plan;
            exec_plan.host_requirements_book = "lfs";
            exec_plan.host_requirements_script = "true";
            PackageNode node;
            node.node_id = "blfs:must-fail-single";
            node.context = ExecContext::HostCrossUser;
            node.steps = {{CommandRole::Build, {"export LEAKED=\"yes\""}, false, ""},
                          {CommandRole::Build, {"false"}, false, ""}};
            exec_plan.nodes.emplace(node.node_id, node);
            exec_plan.execution_order = {node.node_id};

            alfs::runner::BuildOptions exec_options;
            exec_options.dry_run = false;
            exec_options.skip_setup = true;
            exec_options.no_export = true;
            exec_options.track_files = false;
            exec_options.rootfs_dir = rootfs;
            exec_options.sources_dir = sources;
            exec_options.log_dir = logs / "logs4-single-session";
            std::filesystem::create_directories(exec_options.log_dir / "packages");
            std::filesystem::create_directories(exec_options.log_dir / "manifests");
            exec_options.output_file = exec_temp.path / "rootfs4-single-session.tar.zst";

            alfs::runner::Executor executor(exec_options);
            const bool success = executor.execute_plan(exec_plan);
            require(!success, "the failing single-session package fails");

            for (const auto &entry : std::filesystem::directory_iterator(sources))
            {
                require(entry.path().filename().string().find(".alfs-env-") == std::string::npos,
                        "a failed single-session package leaves no env state file");
            }
        }

        if (original_path)
            setenv("PATH", original_path_value.c_str(), 1);
        else
            unsetenv("PATH");
        unsetenv("ALFS_BWRAP");
    }

    return 0;
}
