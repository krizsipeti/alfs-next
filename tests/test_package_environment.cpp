/// @file test_package_environment.cpp
/// @brief Package environment: bootstrap, chroot setup, shells, variables, and post-build passes.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "TestBuildPlan.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::test::create_source_archive;
using alfs::test::make_host_package;
using alfs::test::make_plan;
using alfs::test::read_text;
using alfs::test::require;
using alfs::test::run_plan;
using alfs::test::run_plan_with_options;

/// @brief Runs the Chapter 4 bootstrap commands once and checkpoints them.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_bootstrap(const fs::path &test_root)
{
    const fs::path bootstrap_root = test_root / "bootstrap";
    auto bootstrap_package = make_host_package("test:bootstrap");
    bootstrap_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -e \"$LFS/bootstrap-marker\""}, false});
    auto bootstrap_plan = make_plan(bootstrap_package);
    bootstrap_plan.bootstrap_layout_commands = {"touch \"$LFS/bootstrap-marker\""};
    bootstrap_plan.host_cross_env_script = "LFS=$LFS\n"
                                           "PATH=/usr/bin:/usr/sbin:/bin:/sbin\n"
                                           "export LFS PATH";
    const bool bootstrap_build_succeeded = run_plan(bootstrap_root, bootstrap_plan);
    require(bootstrap_build_succeeded, "Chapter 4 bootstrap command should execute");
    require(fs::is_regular_file(bootstrap_root / "rootfs" / "bootstrap-marker"),
            "Bootstrap command should create its marker");
    std::ifstream bootstrap_state_file(bootstrap_root / "logs" / "build-state.json");
    nlohmann::json bootstrap_state;
    bootstrap_state_file >> bootstrap_state;
    require(bootstrap_state["bootstrap_completed"] == true,
            "Checkpoint should persist completed bootstrap state");
}

/// @brief Gives the build an LFS variable without a trailing slash.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_trailing_slash_rootfs(const fs::path &test_root)
{
    const fs::path trailing_lfs_root = test_root / "trailing-lfs-root";
    const fs::path trailing_lfs_rootfs = trailing_lfs_root / "rootfs";
    fs::create_directories(trailing_lfs_rootfs / "sources");
    auto lfs_environment_package = make_host_package("test:lfs-environment");
    lfs_environment_package.steps.push_back(
        {alfs::core::CommandRole::Build, {R"(printf '%s\n' "$LFS" > "$LFS/lfs-value")"}, false});
    alfs::runner::BuildOptions trailing_lfs_options;
    trailing_lfs_options.allow_file_urls = true; // local fixtures
    trailing_lfs_options.rootfs_dir = fs::path(trailing_lfs_rootfs.string() + "/");
    trailing_lfs_options.sources_dir = trailing_lfs_rootfs / "sources";
    trailing_lfs_options.log_dir = trailing_lfs_root / "logs";
    trailing_lfs_options.output_file = trailing_lfs_root / "rootfs.tar.zst";
    alfs::runner::Executor trailing_lfs_executor(trailing_lfs_options);
    require(trailing_lfs_executor.execute_plan(make_plan(lfs_environment_package)),
            "Package should run with a trailing-slash rootfs path");
    std::ifstream lfs_environment_file(trailing_lfs_rootfs / "lfs-value");
    std::string lfs_environment_value;
    std::getline(lfs_environment_file, lfs_environment_value);
    require(lfs_environment_value == fs::absolute(trailing_lfs_rootfs).lexically_normal().string(),
            "The sandbox LFS environment must not have a trailing slash");
}

/// @brief Runs the Chapter 7 setup in the chroot before its first package.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_chroot_setup(const fs::path &test_root)
{
    const fs::path chroot_root = test_root / "chroot-setup";
    const fs::path chroot_rootfs = chroot_root / "rootfs";
    test_helpers::prepare_chroot_bash(chroot_rootfs);
    auto chroot_package = make_host_package("test:chroot-package");
    chroot_package.context = alfs::core::ExecContext::ChrootRoot;
    chroot_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"printf package >> /chroot-order && "
          "printf '%s %s' \"$MAKEFLAGS\" \"$TESTSUITEFLAGS\" > /testsuiteflags"},
         false});
    auto chroot_plan = make_plan(chroot_package);
    chroot_plan.chroot_setup_commands = {"printf setup >> /chroot-order"};
    alfs::runner::BuildOptions chroot_options;
    chroot_options.allow_file_urls = true; // local fixtures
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
    {
        std::ifstream flags_file(chroot_rootfs / "testsuiteflags");
        std::string makeflags;
        std::string testsuiteflags;
        flags_file >> makeflags >> testsuiteflags;
        require(makeflags.starts_with("-j") && testsuiteflags == makeflags,
                "Chroot steps should get TESTSUITEFLAGS with the job count (section 7.4)");
    }
    std::ifstream chroot_state_file(chroot_root / "logs" / "build-state.json");
    nlohmann::json chroot_state;
    chroot_state_file >> chroot_state;
    require(chroot_state["version"] == 8 && chroot_state["chroot_setup_completed"] == true,
            "Checkpoint v7 should persist completed Chapter 7 setup");
}

/// @brief Removes obsolete Libtool archives but keeps ImageMagick's modules.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_libtool_archive_cleanup(const fs::path &test_root)
{
    const fs::path la_cleanup_root = test_root / "la-cleanup";
    const fs::path la_cleanup_rootfs = la_cleanup_root / "rootfs";
    test_helpers::prepare_chroot_bash(la_cleanup_rootfs);
    fs::create_directories(la_cleanup_rootfs / "usr" / "lib");
    fs::create_directories(la_cleanup_rootfs / "usr" / "local" / "lib");
    fs::create_directories(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                           "modules-Q16HDRI" / "coders");
    {
        std::ofstream obsolete_la(la_cleanup_rootfs / "usr" / "lib" / "libfoo.la");
        obsolete_la << "obsolete\n";
        std::ofstream local_obsolete_la(la_cleanup_rootfs / "usr" / "local" / "lib" /
                                        "liblocal.la");
        local_obsolete_la << "obsolete\n";
        std::ofstream imagemagick_la(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                                     "modules-Q16HDRI" / "coders" / "png.la");
        imagemagick_la << "required module metadata\n";
    }
    auto la_cleanup_package = make_host_package("test:la-cleanup");
    la_cleanup_package.context = alfs::core::ExecContext::ChrootRoot;
    la_cleanup_package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    const auto la_cleanup_plan = make_plan(la_cleanup_package);
    alfs::runner::BuildOptions la_cleanup_options;
    la_cleanup_options.allow_file_urls = true; // local fixtures
    la_cleanup_options.rootfs_dir = la_cleanup_rootfs;
    la_cleanup_options.sources_dir = la_cleanup_rootfs / "sources";
    la_cleanup_options.log_dir = la_cleanup_root / "logs";
    la_cleanup_options.output_file = la_cleanup_root / "rootfs.tar.zst";
    la_cleanup_options.del_la_files = true;
    alfs::runner::Executor la_cleanup_executor(la_cleanup_options);
    require(la_cleanup_executor.execute_plan(la_cleanup_plan),
            "Chroot package should finish with Libtool archive cleanup enabled");
    require(!fs::exists(la_cleanup_rootfs / "usr" / "lib" / "libfoo.la") &&
                !fs::exists(la_cleanup_rootfs / "usr" / "local" / "lib" / "liblocal.la"),
            "Obsolete .la files should be removed from both library directories");
    require(fs::is_regular_file(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                                "modules-Q16HDRI" / "coders" / "png.la"),
            "ImageMagick .la files should be preserved");
}

/// @brief Keeps the Libtool archive cleanup inside the rootfs when usr/local links out of it.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_libtool_archive_cleanup_through_link(const fs::path &test_root)
{
    // A link a package planted on the way (usr/local -> <host path>) must
    // not lead the cleanup out of the rootfs, while the files inside it go.
    const fs::path linked_la_root = test_root / "la-cleanup-link";
    const fs::path linked_la_rootfs = linked_la_root / "rootfs";
    const fs::path la_outside = linked_la_root / "outside";
    test_helpers::prepare_chroot_bash(linked_la_rootfs);
    fs::create_directories(linked_la_rootfs / "usr" / "lib");
    fs::create_directories(la_outside / "lib");
    std::ofstream(la_outside / "lib" / "host.la") << "host\n";
    std::ofstream(linked_la_rootfs / "usr" / "lib" / "libfoo.la") << "obsolete\n";
    fs::create_symlink(la_outside, linked_la_rootfs / "usr" / "local");
    auto linked_la_package = make_host_package("test:la-cleanup-link");
    linked_la_package.context = alfs::core::ExecContext::ChrootRoot;
    linked_la_package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    alfs::runner::BuildOptions linked_la_options;
    linked_la_options.allow_file_urls = true; // local fixtures
    linked_la_options.rootfs_dir = linked_la_rootfs;
    linked_la_options.sources_dir = linked_la_rootfs / "sources";
    linked_la_options.log_dir = linked_la_root / "logs";
    linked_la_options.output_file = linked_la_root / "rootfs.tar.zst";
    linked_la_options.del_la_files = true;
    alfs::runner::Executor linked_la_executor(linked_la_options);
    require(linked_la_executor.execute_plan(make_plan(linked_la_package)),
            "A rootfs whose usr/local links to the host should still build");
    require(fs::is_regular_file(la_outside / "lib" / "host.la"),
            "A host .la file must never be removed through a directory link");
    require(!fs::exists(linked_la_rootfs / "usr" / "lib" / "libfoo.la"),
            "The .la files inside the rootfs should still be removed");
}

/// @brief Keeps profile.d variables for later chroot packages but out of host packages.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_profile_environment(const fs::path &test_root)
{
    const fs::path profile_root = test_root / "profile-environment";
    const fs::path profile_rootfs = profile_root / "rootfs";
    test_helpers::prepare_chroot_bash(profile_rootfs);
    fs::create_directories(profile_rootfs / "etc" / "profile.d");
    alfs::core::PackageNode profile_kernel;
    profile_kernel.node_id = "lfs:ch-bootable-kernel";
    profile_kernel.xml_id = "ch-bootable-kernel";
    profile_kernel.name = "Kernel setup trigger";
    profile_kernel.context = alfs::core::ExecContext::ChrootRoot;
    alfs::core::PackageNode profile_writer;
    profile_writer.node_id = "glfs:xorg-env";
    profile_writer.name = "Xorg environment";
    profile_writer.context = alfs::core::ExecContext::ChrootRoot;
    profile_writer.steps.push_back({alfs::core::CommandRole::Build,
                                    {"printf '%s\\n' 'export XORG_CONFIG=\"--prefix=/usr\"' "
                                     "'pathprepend /opt/xorg/bin' 'export LANG=hu_HU.UTF-8' "
                                     "> /etc/profile.d/xorg.sh; source /etc/profile; "
                                     "test \"$XORG_CONFIG\" = \"--prefix=/usr\""},
                                    false});
    alfs::core::PackageNode host_cross_check;
    host_cross_check.node_id = "test:host-cross-profile-isolation";
    host_cross_check.name = host_cross_check.node_id;
    host_cross_check.context = alfs::core::ExecContext::HostCrossUser;
    host_cross_check.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -z \"${XORG_CONFIG+x}\""}, false});
    alfs::core::PackageNode profile_consumer;
    profile_consumer.node_id = "glfs:xorg-consumer";
    profile_consumer.name = "Xorg environment consumer";
    profile_consumer.context = alfs::core::ExecContext::ChrootRoot;
    // BLFS profile.d scripts extend PATH with the book's pathprepend helper.
    profile_consumer.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"test \"$XORG_CONFIG\" = \"--prefix=/usr\" && "
          "test \"${PATH%%:*}\" = /opt/xorg/bin && test -z \"${LANG+x}\""},
         false});
    alfs::core::PackageNode unprivileged_profile_consumer;
    unprivileged_profile_consumer.node_id = "glfs:xorg-unprivileged-consumer";
    unprivileged_profile_consumer.name = "Unprivileged Xorg environment consumer";
    unprivileged_profile_consumer.context = alfs::core::ExecContext::ChrootUnprivileged;
    unprivileged_profile_consumer.steps.push_back(
        {alfs::core::CommandRole::Build, {R"(test "$XORG_CONFIG" = "--prefix=/usr")"}, false});
    alfs::core::BuildPlan profile_plan;
    profile_plan.profile = "lfs";
    profile_plan.host_requirements_book = "lfs";
    profile_plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    profile_plan.execution_order = {profile_kernel.node_id, profile_writer.node_id,
                                    host_cross_check.node_id, profile_consumer.node_id,
                                    unprivileged_profile_consumer.node_id};
    for (const auto &node : {profile_kernel, profile_writer, host_cross_check, profile_consumer,
                             unprivileged_profile_consumer})
        profile_plan.nodes.emplace(node.node_id, node);
    alfs::runner::BuildOptions profile_options;
    profile_options.allow_file_urls = true; // local fixtures
    profile_options.rootfs_dir = profile_rootfs;
    profile_options.sources_dir = profile_rootfs / "sources";
    profile_options.log_dir = profile_root / "logs";
    profile_options.output_file = profile_root / "rootfs.tar.zst";
    alfs::runner::Executor profile_executor(profile_options);
    require(profile_executor.execute_plan(profile_plan),
            "Chroot profile variables should persist without leaking into HostCrossUser");
    require(fs::is_regular_file(profile_rootfs / "etc" / "profile"),
            "System configuration should create a missing /etc/profile");
    {
        std::ifstream profile_file(profile_rootfs / "etc" / "profile");
        const std::string profile_contents((std::istreambuf_iterator<char>(profile_file)),
                                           std::istreambuf_iterator<char>());
        require(profile_contents.find("/etc/profile.d/*.sh") != std::string::npos,
                "Default /etc/profile should source profile.d scripts");
    }
}

/// @brief Shows bootstrap, Chapter 7 setup, and extraction in a dry run.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_dry_run(const fs::path &test_root)
{
    const fs::path dry_run_root = test_root / "dry-run";
    auto dry_run_package = make_host_package("test:dry-run-archive");
    dry_run_package.context = alfs::core::ExecContext::ChrootRoot;
    dry_run_package.artifacts.push_back({"", "dry-run-package.tar.xz", "", "", false});
    dry_run_package.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    auto dry_run_plan = make_plan(dry_run_package);
    dry_run_plan.bootstrap_layout_commands = {"mkdir -pv $LFS/tools"};
    dry_run_plan.chroot_setup_commands = {"mkdir -pv /etc"};
    alfs::runner::BuildOptions dry_run_options;
    dry_run_options.allow_file_urls = true; // local fixtures
    dry_run_options.rootfs_dir = dry_run_root / "rootfs";
    dry_run_options.sources_dir = dry_run_options.rootfs_dir / "sources";
    dry_run_options.log_dir = dry_run_root / "logs";
    dry_run_options.output_file = dry_run_root / "rootfs.tar.zst";
    dry_run_options.dry_run = true;
    alfs::runner::Executor dry_run_executor(dry_run_options);
    const std::ostringstream dry_run_output;
    std::streambuf *original_output = std::cout.rdbuf(dry_run_output.rdbuf());
    const bool dry_run_succeeded = dry_run_executor.execute_plan(dry_run_plan);
    std::cout.rdbuf(original_output);
    require(dry_run_succeeded, "Dry-run should complete successfully");
    require(dry_run_output.str().find("[DRY-RUN BOOTSTRAP] mkdir -pv $LFS/tools") !=
                std::string::npos,
            "Dry-run should display Chapter 4 bootstrap commands");
    require(dry_run_output.str().find("[DRY-RUN CHROOT-SETUP] mkdir -pv /etc") != std::string::npos,
            "Dry-run should display Chapter 7 setup commands before chroot nodes");
    require(dry_run_output.str().find("[DRY-RUN EXTRACT] tar -xf ") != std::string::npos,
            "Dry-run should display primary archive extraction");
    require(dry_run_output.str().find("dry-run-package.tar.xz") != std::string::npos,
            "Dry-run extraction log should include the archive filename");
}

/// @brief Switches off the test suite options of meson and cmake for test_level none.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_test_switches(const fs::path &test_root)
{
    // test_level = "none": the package's own test suite is not even built.
    const fs::path switch_root = test_root / "test-switches";
    const fs::path switch_rootfs = switch_root / "rootfs";
    const fs::path switch_sources = switch_rootfs / "sources";
    test_helpers::prepare_chroot_bash(switch_rootfs);
    fs::create_directories(switch_sources / "meson-tests");
    std::ofstream(switch_sources / "meson-tests" / "meson_options.txt")
        << "# test options\n"
           "option('docs', type: 'boolean', value: true)\n"
           "option('tests',\n"
           "       description: 'Build the test suite (tests)',\n"
           "       type: 'boolean',\n"
           "       value: true)\n"
           "option('installed_tests', type : 'feature', value : 'auto')\n"
           "option('test', type: 'feature', value: 'disabled') # a plugin\n"
           "option('build-tests', type: 'combo', choices: ['true', 'unsafe', 'false'])\n";
    create_source_archive(switch_sources, "meson-tests", "meson-tests.tar.gz", "-czf");
    auto switch_package = make_host_package("test:test-switches");
    switch_package.context = alfs::core::ExecContext::ChrootRoot;
    switch_package.artifacts.push_back({"", "meson-tests.tar.gz", "", "", false});
    switch_package.steps.push_back({alfs::core::CommandRole::Build,
                                    {"meson() { printf '%s\\n' \"$*\" >> /meson-args; }\n"
                                     "cmake() { printf '%s\\n' \"$*\" >> /cmake-args; }\n"
                                     "meson setup .. -D installed_tests=enabled --prefix=/usr\n"
                                     "cmake -B build -S ."},
                                    false});
    alfs::runner::BuildOptions switch_options;
    switch_options.allow_file_urls = true;
    switch_options.test_level = "none";
    require(run_plan_with_options(switch_root, make_plan(switch_package), switch_options),
            "A package with meson test options builds");
    require(read_text(switch_rootfs / "meson-args") ==
                "setup -Dtests=false -Dbuild-tests=false --wrap-mode=nodownload .. "
                "-D installed_tests=enabled "
                "--prefix=/usr\n",
            "meson setup gets the test options off, but not the one the book sets");
    require(read_text(switch_rootfs / "cmake-args") ==
                "-DBUILD_TESTING=OFF -DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -S .\n",
            "a configuring cmake call gets BUILD_TESTING=OFF");
    require(read_text(switch_root / "logs" / "packages" / "test-test-switches.log")
                    .find("test suite not built (test_level = none): -Dtests=false "
                          "-Dinstalled_tests=disabled -Dbuild-tests=false") != std::string::npos,
            "the package log names the switched-off options");

    // With tests requested (the package is rebuilt), nothing is added.
    fs::remove(switch_rootfs / "meson-args");
    fs::remove(switch_rootfs / "cmake-args");
    switch_options.test_level = "all";
    switch_options.run_tests = true;
    switch_options.resume = true;
    require(run_plan_with_options(switch_root, make_plan(switch_package), switch_options),
            "The package builds again with tests requested");
    require(read_text(switch_rootfs / "meson-args") ==
                    "setup --wrap-mode=nodownload .. -D installed_tests=enabled --prefix=/usr\n" &&
                read_text(switch_rootfs / "cmake-args") ==
                    "-DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -S .\n",
            "with tests requested the commands stay as the book wrote them");
}

/// @brief Runs a package's steps in one shell that keeps its directory and environment.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_continuous_package_shell(const fs::path &test_root)
{
    const fs::path continuous_root = test_root / "continuous-package-shell";
    const fs::path continuous_rootfs = continuous_root / "rootfs";
    const fs::path continuous_sources = continuous_rootfs / "sources";
    const fs::path continuous_bin = continuous_rootfs / "test-bin";
    fs::create_directories(continuous_bin);
    create_source_archive(continuous_sources, "continuous-source", "continuous-source.tar.gz",
                          "-czf",
                          "#!/bin/bash\n"
                          "printf '%s\\n' \"$PWD\" > \"$LFS/configure-pwd\"\n");
    {
        std::ofstream mock_make(continuous_bin / "make");
        mock_make << "#!/bin/bash\n"
                  << "printf '%s|%s|%s\\n' \"$*\" \"$PWD\" "
                     "\"${ALFS_CONTINUOUS_STATE:-unset}\" "
                     ">> \"$LFS/make-events\"\n";
        mock_make.close();
        if (!mock_make)
            throw std::runtime_error("Unable to create the continuous-shell mock make.");
        fs::permissions(continuous_bin / "make",
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
    }

    auto continuous_package = make_host_package("test:continuous-package-shell");
    continuous_package.artifacts.push_back({"", "continuous-source.tar.gz", "", "", false});
    continuous_package.env_overrides["PATH"] =
        continuous_bin.string() + ":/usr/bin:/usr/sbin:/bin:/sbin";
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"mkdir build && cd build"}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"../configure"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"export ALFS_CONTINUOUS_STATE=persisted"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'continued' \\"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"> \"$LFS/continued-output\""}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Test,
                                        {R"(printf 'ran\n' > "$LFS/test-step-ran"; cd / && false)"},
                                        true});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"make install"}, false});

    const auto continuous_plan = make_plan(continuous_package);
    alfs::runner::BuildOptions continuous_options;
    continuous_options.allow_file_urls = true; // local fixtures
    continuous_options.rootfs_dir = continuous_rootfs;
    continuous_options.sources_dir = continuous_sources;
    continuous_options.log_dir = continuous_root / "logs";
    continuous_options.output_file = continuous_root / "rootfs.tar.zst";
    continuous_options.run_tests = true;
    alfs::runner::Executor continuous_executor(continuous_options);
    require(continuous_executor.execute_plan(continuous_plan),
            "Multi-step package should execute in one shell session");
    const std::string expected_build_directory =
        (continuous_sources / "continuous-source" / "build").string();
    {
        std::ifstream configure_pwd_file(continuous_rootfs / "configure-pwd");
        std::string configure_pwd;
        std::getline(configure_pwd_file, configure_pwd);
        require(configure_pwd == expected_build_directory,
                "The next userinput should retain the build directory");
    }
    {
        std::ifstream make_events_file(continuous_rootfs / "make-events");
        std::vector<std::string> make_events;
        std::string event;
        while (std::getline(make_events_file, event))
            make_events.push_back(event);
        require(make_events.size() == 2 &&
                    make_events[0] == "|" + expected_build_directory + "|persisted" &&
                    make_events[1] == "install|" + expected_build_directory + "|persisted",
                "Directory and exported environment should survive build and test steps");
    }
    require(!fs::exists(continuous_sources / "continuous-source"),
            "Successful continuous-shell package should clean its source tree");
    require(fs::is_regular_file(continuous_rootfs / "test-step-ran"),
            "Enabled allow-failure test step should execute in its subshell");
    {
        std::ifstream continued_output_file(continuous_rootfs / "continued-output");
        std::string continued_output;
        std::getline(continued_output_file, continued_output);
        require(continued_output == "continued",
                "Trailing backslash continuations should span adjacent steps");
    }
}

/// @brief Exports optimization flags only to eligible chroot packages.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_optimization_flags(const fs::path &test_root)
{
    const fs::path optimization_root = test_root / "optimization-flags";
    const fs::path optimization_blacklist = optimization_root / "opt_blacklist.toml";
    fs::create_directories(optimization_root);
    {
        std::ofstream blacklist(optimization_blacklist);
        blacklist << "packages = [\"ch-system-glibc\"]\n";
    }
    auto optimization_host = make_host_package("test:optimization-host");
    optimization_host.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"if [[ -v CFLAGS || -v CXXFLAGS || -v LDFLAGS || -v RUSTFLAGS ]]; "
          "then exit 31; fi"},
         false});
    auto optimization_plan = make_plan(optimization_host);
    alfs::core::PackageNode blacklisted_package;
    blacklisted_package.node_id = "lfs:ch-system-glibc";
    blacklisted_package.xml_id = "ch-system-glibc";
    blacklisted_package.name = "glibc";
    blacklisted_package.context = alfs::core::ExecContext::ChrootRoot;
    blacklisted_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"if [[ -v CFLAGS || -v CXXFLAGS || -v LDFLAGS || -v RUSTFLAGS ]]; "
          "then exit 32; fi"},
         false});
    optimization_plan.execution_order.push_back(blacklisted_package.node_id);
    optimization_plan.nodes.emplace(blacklisted_package.node_id, blacklisted_package);
    alfs::core::PackageNode optimized_package;
    optimized_package.node_id = "test:optimization-target";
    optimized_package.xml_id = "optimization-target";
    optimized_package.name = "optimization-target";
    optimized_package.context = alfs::core::ExecContext::ChrootRoot;
    optimized_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"test \"$CFLAGS\" = '-O3 -pipe -march=native' && "
          "test \"$CXXFLAGS\" = '-O3 -pipe -march=native' && "
          "test \"$LDFLAGS\" = '-Wl,-O1,--as-needed' && "
          "test \"$RUSTFLAGS\" = '-C target-cpu=native -C opt-level=3'"},
         false});
    optimization_plan.execution_order.push_back(optimized_package.node_id);
    optimization_plan.nodes.emplace(optimized_package.node_id, optimized_package);

    alfs::runner::BuildOptions optimization_options;
    optimization_options.allow_file_urls = true; // local fixtures
    optimization_options.cflags = "-O3 -pipe -march=native";
    optimization_options.cxxflags = "-O3 -pipe -march=native";
    optimization_options.ldflags = "-Wl,-O1,--as-needed";
    optimization_options.rustflags = "-C target-cpu=native -C opt-level=3";
    optimization_options.opt_blacklist_path = optimization_blacklist;
    test_helpers::prepare_chroot_bash(optimization_root / "build" / "rootfs");
    require(
        run_plan_with_options(optimization_root / "build", optimization_plan, optimization_options),
        "Optimization flags should be absent for host and blacklisted builds and exported to "
        "eligible chroot builds");
}

/// @brief Checks the job variables of a package and the memory-limited choice.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a variable is missing or the memory limit is ignored.
void test_package_job_environment(const fs::path &test_root)
{
    auto package = make_host_package("test:jobs");
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"printf '%s %s %s %s%s' \"$MAKEFLAGS\" \"$NINJAJOBS\" "
                              "\"$CMAKE_BUILD_PARALLEL_LEVEL\" \"$CARGO_BUILD_JOBS\" "
                              "\"${TESTSUITEFLAGS+ set}\" > \"$LFS/jobs\""},
                             false});
    const auto read_jobs = [](const fs::path &root)
    {
        std::ifstream input(root / "rootfs" / "jobs");
        std::string line;
        std::getline(input, line);
        return line;
    };

    alfs::runner::BuildOptions fixed;
    fixed.allow_file_urls = true; // local fixtures
    fixed.jobs = 3;
    require(run_plan_with_options(test_root / "jobs-fixed", make_plan(package), fixed),
            "The fixed-jobs package should build");
    require(read_jobs(test_root / "jobs-fixed") == "-j3 3 3 3",
            "make, ninja, CMake, and Cargo should all get the configured job count, and "
            "the lfs user's environment (section 4.4) no TESTSUITEFLAGS");

    alfs::runner::BuildOptions adaptive;
    adaptive.allow_file_urls = true; // local fixtures
    adaptive.jobs = 3;
    adaptive.adaptive_jobs = true;
    // More reserve than any host has: memory allows a single job.
    adaptive.memory_reserve_mb = std::int64_t{1} << 30;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool built = false;
    try
    {
        built = run_plan_with_options(test_root / "jobs-adaptive", make_plan(package), adaptive);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    require(built, "The adaptive-jobs package should build");
    require(read_jobs(test_root / "jobs-adaptive") == "-j1 1 1 1",
            "Memory below the reserve should leave one job");
    require(captured.str().find("[JOBS] test:jobs: -j1, limited by memory") != std::string::npos,
            "The console should say memory limited the jobs");
    std::ifstream log(test_root / "jobs-adaptive" / "logs" / "packages" / "test-jobs.log");
    const std::string log_text((std::istreambuf_iterator<char>(log)),
                               std::istreambuf_iterator<char>());
    require(log_text.find("alfs-next: parallel jobs -j1, limited by memory") != std::string::npos,
            "The package log should record the choice");
}

/// @brief Checks dry-run stripping output and successful chroot handling without strip.
///
/// @param test_root Temporary directory reserved for the stripping checks.
/// @return None.
/// @throws std::runtime_error If dry-run output or clean chroot completion is incorrect.
void test_optional_debug_symbol_stripping(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    const fs::path dry_run_directory = test_root / "strip-dry-run";
    alfs::runner::BuildOptions dry_run_options;
    dry_run_options.allow_file_urls = true; // local fixtures
    dry_run_options.rootfs_dir = dry_run_directory / "rootfs";
    dry_run_options.sources_dir = dry_run_options.rootfs_dir / "sources";
    dry_run_options.log_dir = dry_run_directory / "logs";
    dry_run_options.output_file = dry_run_directory / "rootfs.tar.zst";
    dry_run_options.strip_binaries = true;
    dry_run_options.dry_run = true;

    const std::ostringstream dry_run_output;
    std::streambuf *original_output = std::cout.rdbuf(dry_run_output.rdbuf());
    bool dry_run_succeeded = false;
    try
    {
        alfs::runner::Executor executor(dry_run_options);
        dry_run_succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(dry_run_succeeded, "Strip dry-run should complete successfully");
    require(dry_run_output.str().find("[DRY-RUN STRIP] Stripping debug symbols in ChrootRoot\n") !=
                std::string::npos,
            "Strip dry-run should announce the planned ChrootRoot operation");
    require(!fs::exists(dry_run_options.output_file),
            "Strip dry-run must not export a rootfs archive");

    const fs::path chroot_directory = test_root / "strip-unavailable";
    alfs::runner::BuildOptions chroot_options;
    chroot_options.allow_file_urls = true; // local fixtures
    chroot_options.rootfs_dir = chroot_directory / "rootfs";
    chroot_options.sources_dir = chroot_options.rootfs_dir / "sources";
    chroot_options.log_dir = chroot_directory / "logs";
    chroot_options.output_file = chroot_directory / "rootfs.tar.zst";
    chroot_options.strip_binaries = true;
    test_helpers::prepare_chroot_bash(chroot_options.rootfs_dir);
    require(!fs::exists(chroot_options.rootfs_dir / "usr" / "bin" / "strip"),
            "The fixture should exercise the missing-strip warning path");

    const std::ostringstream chroot_output;
    original_output = std::cout.rdbuf(chroot_output.rdbuf());
    bool chroot_succeeded = false;
    try
    {
        alfs::runner::Executor executor(chroot_options);
        chroot_succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(chroot_succeeded, "A missing chroot strip command should not fail the build");
    require(chroot_output.str().find(
                "[STRIP] Stripping debug symbols from libraries and binaries...\n") !=
                std::string::npos,
            "The non-dry-run build should invoke the final strip phase");
    require(fs::is_regular_file(chroot_options.output_file),
            "Build should export its rootfs after strip is unavailable");
}

/// @brief Checks the strip pass on linker scripts and the manifest digests it changes.
///
/// @details A fake `strip` rewrites fixture files and, like binutils, fails
/// on a GNU ld script such as glibc's libm.a. The build must not fail on the
/// script, the C runtime keeps its symbols, and the package manifest must
/// record the stripped digests so uninstall still removes the files.
///
/// @param test_root Temporary directory reserved for the strip checks.
/// @throws std::runtime_error If any check fails.
void test_strip_skips_linker_scripts_and_refreshes_manifests(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    const fs::path directory = test_root / "strip-manifests";
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = directory / "logs";
    options.output_file = directory / "rootfs.tar.zst";
    options.strip_binaries = true;
    const fs::path &rootfs = options.rootfs_dir;
    test_helpers::prepare_chroot_bash(rootfs);
    for (const char *program : {"cp", "mv", "rm", "find"})
        test_helpers::copy_host_program(rootfs, program);

    const auto write_file = [&](const std::string &path, const std::string &text,
                                fs::perms perms = fs::perms::owner_read | fs::perms::owner_write)
    {
        const fs::path host_path = rootfs / fs::path(path).relative_path();
        fs::create_directories(host_path.parent_path());
        std::ofstream(host_path, std::ios::binary | std::ios::trunc) << text;
        fs::permissions(host_path, perms);
    };
    const auto read_file = [&](const std::string &path)
    {
        std::ifstream input(rootfs / fs::path(path).relative_path(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const fs::perms executable = fs::perms::owner_all | fs::perms::group_read |
                                 fs::perms::group_exec | fs::perms::others_read |
                                 fs::perms::others_exec;
    // Only FIXTURE files change, so the copied host tools keep working.
    write_file("/usr/bin/strip",
               "#!/bin/bash\n"
               "mode=\"$1\"; file=\"${@: -1}\"\n"
               "IFS= read -r first < \"$file\" || true\n"
               "case \"$first\" in\n"
               "  GROUP*|INPUT*|'/*'*) echo \"strip: $file: file format not recognized\" >&2;"
               " exit 1 ;;\n"
               "  FIXTURE*) printf 'stripped %s\\n' \"$mode\" > \"$file\" ;;\n"
               "esac\n",
               executable);
    const std::string linker_script =
        "/* GNU ld script */\nGROUP ( /usr/lib/libm-2.40.a /usr/lib/libmvec.a )\n";
    write_file("/usr/libx32/libm.a", linker_script);
    write_file("/usr/libx32/libfixture.a", "FIXTURE archive\n");
    write_file("/usr/libx32/libc.so.6", "FIXTURE libc\n", executable);
    write_file("/usr/libx32/libz.so.1", "FIXTURE libz\n", executable);
    write_file("/usr/bin/tool", "FIXTURE tool with debug info\n", executable);

    alfs::runner::PackageManifest manifest;
    manifest.node_id = "lfs:tool";
    manifest.node_hash = "hash";
    for (const std::string path : {"/usr/bin/tool", "/usr/libx32/libz.so.1", "/usr/libx32/libm.a"})
    {
        alfs::runner::TrackedFile entry;
        entry.path = path;
        entry.type = "file";
        entry.size = read_file(path).size();
        entry.mode = 0755;
        entry.sha256 = alfs::runner::compute_file_sha256(rootfs / fs::path(path).relative_path());
        manifest.files.push_back(entry);
    }
    const fs::path manifest_path = alfs::runner::package_manifest_path(rootfs, manifest.node_id);
    alfs::runner::save_package_manifest(manifest, manifest_path);

    const std::ostringstream output;
    std::streambuf *original_output = std::cout.rdbuf(output.rdbuf());
    bool succeeded = false;
    try
    {
        alfs::runner::Executor executor(options);
        succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(succeeded, "A GNU ld script among the static libraries must not fail stripping");
    require(read_file("/usr/libx32/libm.a") == linker_script,
            "The ld script must be left untouched");
    require(read_file("/usr/libx32/libfixture.a") == "stripped --strip-debug\n",
            "Static archives keep their symbol tables");
    require(read_file("/usr/libx32/libc.so.6") == "stripped --strip-debug\n",
            "The C library keeps its symbols for debuggers");
    require(read_file("/usr/libx32/libz.so.1") == "stripped --strip-unneeded\n",
            "Ordinary shared libraries are fully stripped");
    require(read_file("/usr/bin/tool") == "stripped --strip-unneeded\n",
            "Executables are fully stripped");
    require(!fs::exists(rootfs / "var/lib/alfs/.alfs-stripped-files"),
            "The stripped-file list must be removed after use");

    const alfs::runner::PackageManifest refreshed =
        alfs::runner::load_package_manifest(manifest_path);
    for (const alfs::runner::TrackedFile &entry : refreshed.files)
    {
        const fs::path host_path = rootfs / fs::path(entry.path).relative_path();
        require(entry.sha256 == alfs::runner::compute_file_sha256(host_path),
                "Manifest digests must match the stripped files");
        require(entry.size == fs::file_size(host_path),
                "Manifest sizes must match the stripped files");
    }
    require(alfs::runner::uninstall_package_manifest(refreshed, rootfs) == 3,
            "Uninstall must remove the stripped files of the package");
    require(!fs::exists(rootfs / "usr/bin/tool"), "The stripped executable must be removed");
}

/// @brief Saves the Chapter 7 snapshot once and reuses it on resume.
///
/// @param test_root Temporary directory reserved for the snapshot test.
/// @return None.
/// @throws std::runtime_error If setup, package execution, checkpointing, or export fails.
void test_temp_system_snapshot_after_chroot_setup(const fs::path &test_root)
{
    const fs::path snapshot_directory = test_root / "temp-system-snapshot";
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.chroot_setup_commands = {"printf 'chapter7-ready\\n' > /chapter7-ready"};

    alfs::core::PackageNode package;
    package.node_id = "test:after-chapter-7";
    package.name = package.node_id;
    package.context = alfs::core::ExecContext::ChrootRoot;
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"test -f /chapter7-ready && printf 'package-ran\\n' > /package-ran"},
                             false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);

    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = snapshot_directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = snapshot_directory / "logs";
    options.output_file = snapshot_directory / "rootfs.tar.zst";
    options.save_temp_system = true;
    options.temp_system_output = snapshot_directory / "alfs-temp-system.tar.zst";
    test_helpers::prepare_chroot_bash(options.rootfs_dir);

    alfs::runner::Executor executor(options);
    require(executor.execute_plan(plan),
            "Build should complete after saving the temporary system snapshot");
    require(fs::is_regular_file(options.temp_system_output),
            "Chapter 7 setup should produce the temporary system archive");
    require(fs::is_regular_file(options.rootfs_dir / "chapter7-ready") &&
                fs::is_regular_file(options.rootfs_dir / "package-ran"),
            "Chroot setup must complete before the package executes");

    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    require(checkpoint["chroot_setup_completed"] == true && checkpoint["temp_system_saved"] == true,
            "Checkpoint should mark Chapter 7 setup and snapshot export complete");

    const auto old_timestamp = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(options.temp_system_output, old_timestamp);
    const auto snapshot_timestamp = fs::last_write_time(options.temp_system_output);
    options.resume = true;
    alfs::runner::Executor resumed_executor(options);
    require(resumed_executor.execute_plan(plan),
            "Resuming should complete without regenerating the saved snapshot");
    require(fs::last_write_time(options.temp_system_output) == snapshot_timestamp,
            "Resume must not regenerate an already-saved temporary system archive");
}
} // namespace

/// @brief Verifies the environment packages build in and the passes around their builds.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a check fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-package-environment");
    cases.run("bootstrap", [&] { test_bootstrap(temp_root); });
    cases.run("trailing_slash_rootfs", [&] { test_trailing_slash_rootfs(temp_root); });
    cases.run("chroot_setup", [&] { test_chroot_setup(temp_root); });
    cases.run("libtool_archive_cleanup", [&] { test_libtool_archive_cleanup(temp_root); });
    cases.run("libtool_archive_cleanup_through_link",
              [&] { test_libtool_archive_cleanup_through_link(temp_root); });
    cases.run("profile_environment", [&] { test_profile_environment(temp_root); });
    cases.run("dry_run", [&] { test_dry_run(temp_root); });
    cases.run("test_switches", [&] { test_test_switches(temp_root); });
    cases.run("continuous_package_shell", [&] { test_continuous_package_shell(temp_root); });
    cases.run("optimization_flags", [&] { test_optimization_flags(temp_root); });
    cases.run("package_job_environment", [&] { test_package_job_environment(temp_root); });
    cases.run("optional_debug_symbol_stripping",
              [&] { test_optional_debug_symbol_stripping(temp_root); });
    cases.run("strip_skips_linker_scripts_and_refreshes_manifests",
              [&] { test_strip_skips_linker_scripts_and_refreshes_manifests(temp_root); });
    cases.run("temp_system_snapshot_after_chroot_setup",
              [&] { test_temp_system_snapshot_after_chroot_setup(temp_root); });

    fs::remove_all(temp_root);
    return cases.finish();
}
