/// @file test_system_config.cpp
/// @brief System configuration: kernel .config handling, system files, and networking.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/Executor.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>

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

/// @brief Installs a mock make that records the kernel configuration steps.
///
/// @param rootfs Rootfs receiving /usr/bin/make.
/// @throws std::runtime_error If the script cannot be written.
void create_mock_make(const fs::path &rootfs)
{
    const fs::path make_path = rootfs / "usr" / "bin" / "make";
    fs::create_directories(make_path.parent_path());
    std::ofstream make(make_path);
    make << "#!/bin/bash\n"
         << "case \"$1\" in\n"
         << "  mrproper)\n"
         << "    if [[ -f /etc/hostname && -f /etc/locale.conf && "
            "-f /etc/vconsole.conf && -f /etc/fstab ]]; then\n"
         << "      printf 'mrproper:system-config-ready\\n' >> /kernel-events\n"
         << "    else\n"
         << "      printf 'mrproper:system-config-missing\\n' >> /kernel-events\n"
         << "      exit 20\n"
         << "    fi\n"
         << "    ;;\n"
         << "  olddefconfig)\n"
         << "    [[ -f .config ]] || exit 21\n"
         << "    IFS= read -r config_line < .config\n"
         << "    printf 'olddefconfig:%s\\n' \"$config_line\" >> /kernel-events\n"
         << "    ;;\n"
         << "  defconfig)\n"
         << "    printf 'CONFIG_DEFAULT=y\\n' > .config\n"
         << "    printf 'defconfig\\n' >> /kernel-events\n"
         << "    ;;\n"
         << "  *) printf 'build:%s\\n' \"$*\" >> /kernel-events ;;\n"
         << "esac\n";
    make.close();
    if (!make)
        throw std::runtime_error("Unable to create the mock make executable.");
    fs::permissions(make_path, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec | fs::perms::others_read |
                                   fs::perms::others_exec);
}

/// @brief Returns the kernel page node that builds a kernel from an archive.
///
/// @param archive Source archive of the kernel.
/// @return Chroot node that runs `make mrproper` and `make`.
/// @throws None.
alfs::core::PackageNode make_kernel_node(const std::string &archive)
{
    alfs::core::PackageNode kernel;
    kernel.node_id = "lfs:ch-bootable-kernel";
    kernel.xml_id = "ch-bootable-kernel";
    kernel.name = "Linux kernel";
    kernel.context = alfs::core::ExecContext::ChrootRoot;
    kernel.artifacts.push_back({"", archive, "", "", false});
    kernel.steps.push_back({alfs::core::CommandRole::Build, {"make mrproper"}, false});
    kernel.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    return kernel;
}

/// @brief Returns a kernel page node that only triggers the system configuration.
///
/// @return Host node whose single step does nothing.
/// @throws None.
alfs::core::PackageNode make_system_config_trigger()
{
    alfs::core::PackageNode network_kernel;
    network_kernel.node_id = "lfs:ch-bootable-kernel";
    network_kernel.xml_id = "ch-bootable-kernel";
    network_kernel.name = "Network configuration trigger";
    network_kernel.context = alfs::core::ExecContext::HostCrossUser;
    network_kernel.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    return network_kernel;
}

/// @brief Writes the fstab file that a plan's `fstab_file` installs.
///
/// @param path File to write.
/// @return @p path.
/// @throws None.
fs::path write_custom_fstab(const fs::path &path)
{
    std::ofstream(path) << "UUID=1234 / ext4 defaults 1 1\n";
    return path;
}

/// @brief Returns a SysV plan with a Hungarian console and two DNS servers.
///
/// @return Plan whose only node triggers the system configuration.
/// @throws None.
alfs::core::BuildPlan make_sysv_plan()
{
    auto sysv_plan = make_plan(make_system_config_trigger());
    sysv_plan.init_system = "sysv";
    sysv_plan.system.locale = "hu_HU.UTF-8";
    sysv_plan.system.keymap = "hu";
    sysv_plan.system.dns_server = "1.1.1.1";
    sysv_plan.system.secondary_dns_server = "9.9.9.9";
    sysv_plan.system.console_font = "lat2-16";
    sysv_plan.system.console_loglevel = 3;
    return sysv_plan;
}

/// @brief Builds a kernel from a configured .config after writing the system files.
///
/// @details A dry run of the same plan shows the configuration step between
/// `make mrproper` and `make` and creates no logs.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_configured_kernel(const fs::path &test_root)
{
    const fs::path configured_kernel_root = test_root / "configured-kernel";
    const fs::path configured_kernel_rootfs = configured_kernel_root / "rootfs";
    test_helpers::prepare_chroot_bash(configured_kernel_rootfs);
    create_mock_make(configured_kernel_rootfs);
    const fs::path mock_cp_path = configured_kernel_rootfs / "usr" / "bin" / "cp";
    {
        std::ofstream mock_cp(mock_cp_path);
        mock_cp << "#!/bin/bash\n"
                << "while IFS= read -r line || [[ -n \"$line\" ]]; do\n"
                << "  printf '%s\\n' \"$line\"\n"
                << "done < \"$1\" > \"$2\"\n";
        mock_cp.close();
        if (!mock_cp)
            throw std::runtime_error("Unable to create the configured-kernel mock cp.");
        fs::permissions(mock_cp_path, fs::perms::owner_all | fs::perms::group_read |
                                          fs::perms::group_exec | fs::perms::others_read |
                                          fs::perms::others_exec);
    }
    fs::create_directories(configured_kernel_rootfs / "usr" / "share" / "zoneinfo" / "Test");
    {
        std::ofstream zoneinfo(configured_kernel_rootfs / "usr" / "share" / "zoneinfo" / "Test" /
                               "Zone");
        zoneinfo << "test zone\n";
    }
    const fs::path host_kernel_config = test_root / "host-kernel.config";
    {
        std::ofstream kernel_config(host_kernel_config);
        kernel_config << "CONFIG_TEST_SETTING=y\n";
    }
    const fs::path configured_kernel_sources = configured_kernel_rootfs / "sources";
    fs::create_directories(configured_kernel_sources);
    create_source_archive(configured_kernel_sources, "linux-configured", "linux-configured.tar.gz",
                          "-czf");
    const auto configured_kernel = make_kernel_node("linux-configured.tar.gz");
    auto configured_kernel_plan = make_plan(configured_kernel);
    configured_kernel_plan.system.hostname = "plan-host";
    configured_kernel_plan.system.paper_size = "A4";
    const fs::path build_config_path = configured_kernel_root / "distro.toml";
    {
        std::ofstream build_config(build_config_path);
        build_config << "[system]\n"
                     << "hostname = \"test-kernel-host\"\n"
                     << "timezone = \"Test/Zone\"\n"
                     << "locale = \"en_US.UTF-8\"\n"
                     << "keymap = \"uk\"\n"
                     << "paper_size = \"letter\"\n"
                     << "kernel_config = \"" << host_kernel_config.string() << "\"\n"
                     << "root_device = \"/dev/test-root\"\n"
                     << "root_fstype = \"xfs\"\n";
    }
    const auto build_config = alfs::core::DistroConfig::load_from_file(build_config_path.string());
    build_config.apply_system_overrides(configured_kernel_plan.system);
    require(configured_kernel_plan.system.paper_size == "A4",
            "Build-time system overrides should not change plan-time paper size");
    require(configured_kernel_plan.system.hostname == "test-kernel-host",
            "Explicit build-time hostname should override the plan value");
    configured_kernel_plan.distro_name = "Test Distro";
    const bool configured_kernel_succeeded =
        run_plan(configured_kernel_root, configured_kernel_plan);
    require(configured_kernel_succeeded,
            "Kernel .config should be copied and normalized with olddefconfig");

    std::ifstream kernel_events_file(configured_kernel_rootfs / "kernel-events");
    const std::string kernel_events((std::istreambuf_iterator<char>(kernel_events_file)),
                                    std::istreambuf_iterator<char>());
    require(kernel_events.starts_with("mrproper:system-config-ready\n"),
            "Chapter 9-10 files should exist before the kernel starts");
    require(kernel_events.find("olddefconfig:CONFIG_TEST_SETTING=y\n") != std::string::npos,
            "The provided kernel config should be copied after mrproper");
    require(kernel_events.find("olddefconfig:") < kernel_events.find("build:"),
            "olddefconfig should run before the kernel build");
    require(!fs::exists(configured_kernel_sources / "linux-configured"),
            "The configured kernel source tree should be cleaned after success");

    const fs::path configured_etc = configured_kernel_rootfs / "etc";
    auto read_system_file = [&](const std::string &name)
    {
        std::ifstream input(configured_etc / name);
        return std::string((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    };
    require(read_system_file("hostname") == "test-kernel-host\n",
            "System setup should generate the configured hostname");
    require(read_system_file("hosts") == "127.0.0.1 localhost\n"
                                         "127.0.1.1 test-kernel-host\n"
                                         "::1 localhost\n",
            "System setup should generate hosts entries for the configured hostname");
    require(read_system_file("locale.conf") == "LANG=en_US.UTF-8\n",
            "System setup should generate the configured locale");
    require(read_system_file("vconsole.conf") == "KEYMAP=uk\n",
            "System setup should generate the configured keymap");
    require(read_system_file("os-release").find("Test Distro (lfs)") != std::string::npos &&
                read_system_file("lsb-release").find("Test Distro") != std::string::npos,
            "System release files should use the plan distribution and profile");
    require(fs::is_regular_file(configured_etc / "shells") &&
                fs::is_regular_file(configured_etc / "inputrc"),
            "System setup should provide default shells and inputrc files");
    const std::string fstab = read_system_file("fstab");
    require(fstab.find("/dev/test-root  /         xfs") != std::string::npos &&
                fstab.find("devtmpfs        /dev") != std::string::npos,
            "System setup should configure the root and standard filesystems in fstab");
    require(fs::is_symlink(configured_etc / "localtime") &&
                fs::read_symlink(configured_etc / "localtime") ==
                    fs::path("/usr/share/zoneinfo/Test/Zone"),
            "System setup should link localtime to an installed zoneinfo file");
    {
        std::ifstream state_file(configured_kernel_root / "logs" / "build-state.json");
        nlohmann::json state;
        state_file >> state;
        require(state["version"] == 8 && state["system_config_completed"] == true,
                "Checkpoint v7 should persist completed system configuration");
    }

    alfs::runner::BuildOptions kernel_dry_run_options;
    kernel_dry_run_options.allow_file_urls = true; // local fixtures
    kernel_dry_run_options.rootfs_dir = test_root / "kernel-dry-run" / "rootfs";
    kernel_dry_run_options.sources_dir = kernel_dry_run_options.rootfs_dir / "sources";
    kernel_dry_run_options.log_dir = test_root / "kernel-dry-run" / "logs";
    kernel_dry_run_options.output_file = test_root / "kernel-dry-run" / "rootfs.tar.zst";
    kernel_dry_run_options.dry_run = true;
    alfs::runner::Executor kernel_dry_run_executor(kernel_dry_run_options);
    const std::ostringstream kernel_dry_run_output;
    std::streambuf *kernel_original_output = std::cout.rdbuf(kernel_dry_run_output.rdbuf());
    const bool kernel_dry_run_succeeded =
        kernel_dry_run_executor.execute_plan(configured_kernel_plan);
    std::cout.rdbuf(kernel_original_output);
    require(kernel_dry_run_succeeded, "Kernel configuration dry-run should complete");
    require(!fs::exists(kernel_dry_run_options.log_dir),
            "Dry-run must not create log directories or package log files");
    const std::string kernel_dry_run_text = kernel_dry_run_output.str();
    const size_t mrproper_log = kernel_dry_run_text.find("$ make mrproper");
    const size_t kernel_config_log = kernel_dry_run_text.find("[DRY-RUN KERNEL-CONFIG]");
    const size_t make_log = kernel_dry_run_text.find("$ make\n", mrproper_log);
    require(mrproper_log != std::string::npos && kernel_config_log > mrproper_log &&
                make_log > kernel_config_log,
            "Dry-run should show kernel config handling after mrproper and before make");
}

/// @brief Builds a kernel with `make defconfig` and keeps customized system files.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_default_kernel(const fs::path &test_root)
{
    const fs::path default_kernel_root = test_root / "default-kernel";
    const fs::path default_kernel_rootfs = default_kernel_root / "rootfs";
    test_helpers::prepare_chroot_bash(default_kernel_rootfs);
    {
        std::ofstream custom_hostname(default_kernel_rootfs / "etc" / "hostname");
        custom_hostname << "customized-host\n";
    }
    create_mock_make(default_kernel_rootfs);
    const fs::path default_kernel_sources = default_kernel_rootfs / "sources";
    fs::create_directories(default_kernel_sources);
    create_source_archive(default_kernel_sources, "linux-default", "linux-default.tar.gz", "-czf");
    const auto default_kernel = make_kernel_node("linux-default.tar.gz");
    auto default_kernel_plan = make_plan(default_kernel);
    const bool default_kernel_succeeded = run_plan(default_kernel_root, default_kernel_plan);
    require(default_kernel_succeeded,
            "Kernel builds without a custom config should run make defconfig");
    std::ifstream default_kernel_events_file(default_kernel_rootfs / "kernel-events");
    const std::string default_kernel_events(
        (std::istreambuf_iterator<char>(default_kernel_events_file)),
        std::istreambuf_iterator<char>());
    require(default_kernel_events.find("defconfig\n") != std::string::npos &&
                default_kernel_events.find("olddefconfig") == std::string::npos,
            "Kernel builds without a custom config should use make defconfig");
    {
        std::ifstream custom_hostname(default_kernel_rootfs / "etc" / "hostname");
        std::string hostname;
        std::getline(custom_hostname, hostname);
        require(hostname == "customized-host",
                "Existing customized system files should not be overwritten");
    }
}

/// @brief Refuses a plan whose kernel .config does not exist before it builds.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_invalid_kernel_config(const fs::path &test_root)
{
    auto invalid_kernel_plan = make_plan(make_host_package("test:invalid-kernel-config"));
    invalid_kernel_plan.system.kernel_config = (test_root / "missing-kernel.config").string();
    bool missing_kernel_config_rejected = false;
    try
    {
        (void)run_plan(test_root / "invalid-kernel-config", invalid_kernel_plan);
    }
    catch (const std::runtime_error &)
    {
        missing_kernel_config_rejected = true;
    }
    require(missing_kernel_config_rejected,
            "A configured kernel .config path must be validated before build execution");
}

/// @brief Fills the book's systemd network and resolver examples with configured values.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_systemd_network(const fs::path &test_root)
{
    const fs::path network_root = test_root / "systemd-network";
    const fs::path network_rootfs = network_root / "rootfs";
    const fs::path network_directory = network_rootfs / "etc" / "systemd" / "network";
    fs::create_directories(network_directory);
    {
        std::ofstream example_network(network_directory / "10-eth-static.network");
        example_network << "[Match]\n"
                        << "Name=<network-device-name>\n"
                        << "[Network]\n"
                        << "Address=192.168.0.2/24\n"
                        << "Gateway=192.168.0.1\n"
                        << "DNS=192.168.0.1\n";
        std::ofstream custom_network(network_directory / "50-custom.network");
        custom_network << "[Match]\n"
                       << "Name=custom0\n"
                       << "[Network]\n"
                       << "Address=10.0.0.2/24\n";
        std::ofstream example_resolv(network_rootfs / "etc" / "resolv.conf");
        example_resolv << "domain <Your Domain Name>\n"
                       << "nameserver 192.168.0.1\n"
                       << "nameserver <IP address of your secondary nameserver>\n";
    }
    const fs::path network_fstab = write_custom_fstab(network_root / "custom-fstab");
    const auto network_kernel = make_system_config_trigger();
    auto network_plan = make_plan(network_kernel);
    network_plan.system.network_device = "enp0s3";
    // Values that contain the book's own example addresses: each must be
    // replaced once, never again inside an earlier replacement.
    network_plan.system.ip_address = "192.168.0.20";
    network_plan.system.gateway = "192.168.0.254";
    network_plan.system.dns_server = "192.168.0.10";
    network_plan.distro_name = "Net `$x` \\ Distro";
    network_plan.system.secondary_dns_server = "9.9.9.9";
    network_plan.system.domain_name = "localdomain";
    network_plan.system.console_font = "Lat2-Terminus16";
    network_plan.system.console_loglevel = 4;
    network_plan.system.fstab_file = network_fstab.string();
    require(run_plan(network_root, network_plan),
            "Systemd kernel setup should apply network placeholder overrides");
    {
        std::ifstream configured_network(network_directory / "10-eth-static.network");
        const std::string contents((std::istreambuf_iterator<char>(configured_network)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("Name=enp0s3") != std::string::npos &&
                    contents.find("Address=192.168.0.20/24\n") != std::string::npos &&
                    contents.find("Gateway=192.168.0.254\n") != std::string::npos,
                "Network interface, address, and gateway placeholders should be replaced");
        require(contents.find("DNS=192.168.0.10\nDNS=9.9.9.9\n") != std::string::npos,
                "The example DNS line should list the primary and secondary servers");
        std::ifstream untouched_network(network_directory / "50-custom.network");
        const std::string custom_contents((std::istreambuf_iterator<char>(untouched_network)),
                                          std::istreambuf_iterator<char>());
        require(custom_contents == "[Match]\nName=custom0\n[Network]\nAddress=10.0.0.2/24\n",
                "Network files without standard placeholders should remain unchanged");
        std::ifstream configured_resolv(network_rootfs / "etc" / "resolv.conf");
        const std::string resolv_contents((std::istreambuf_iterator<char>(configured_resolv)),
                                          std::istreambuf_iterator<char>());
        require(resolv_contents ==
                    "domain localdomain\nnameserver 192.168.0.10\nnameserver 9.9.9.9\n",
                "DNS placeholders should be replaced in /etc/resolv.conf");
        const auto read_etc = [&](const fs::path &relative)
        {
            std::ifstream input(network_rootfs / "etc" / relative);
            return std::string((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
        };
        require(read_etc("systemd/resolved.conf.d/50-alfs-dns.conf") ==
                    "[Resolve]\nDNS=192.168.0.10 9.9.9.9\nDomains=localdomain\n",
                "systemd targets should get a resolved drop-in with both DNS servers");
        // os-release values follow shell double-quote rules.
        require(read_etc("os-release").find("NAME=\"Net \\`\\$x\\` \\\\ Distro\"\n") !=
                    std::string::npos,
                "os-release should escape $, `, and \\ in quoted values");
        require(read_etc("vconsole.conf") == "KEYMAP=us\nFONT=Lat2-Terminus16\n",
                "vconsole.conf should name the configured console font");
        require(read_etc("sysctl.d/50-alfs-console-loglevel.conf") == "kernel.printk = 4 4 1 7\n",
                "systemd targets should set the console log level through sysctl");
        require(read_etc("fstab") == "UUID=1234 / ext4 defaults 1 1\n",
                "A configured fstab file should replace the generated /etc/fstab");
        require(!fs::exists(network_rootfs / "etc" / "sysconfig" / "console"),
                "systemd targets should not get the SysV console file");
    }
}

/// @brief Gives a static IPv6 address without a prefix /64, not /24.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_static_ipv6(const fs::path &test_root)
{
    const fs::path ipv6_root = test_root / "systemd-ipv6";
    fs::create_directories(ipv6_root / "rootfs" / "etc");
    auto ipv6_plan = make_plan(make_system_config_trigger());
    ipv6_plan.system.network_mode = "static";
    ipv6_plan.system.ip_address = "fd00::5";
    ipv6_plan.system.fstab_file = write_custom_fstab(ipv6_root / "custom-fstab").string();
    require(run_plan(ipv6_root, ipv6_plan), "A static IPv6 network should be configured");
    std::ifstream network(ipv6_root / "rootfs/etc/systemd/network/10-eth-static.network");
    const std::string contents((std::istreambuf_iterator<char>(network)),
                               std::istreambuf_iterator<char>());
    require(contents.find("Address=fd00::5/64\n") != std::string::npos,
            "An IPv6 address without a prefix should get /64");
}

/// @brief Writes the SysV console and resolver files.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_sysv_system_files(const fs::path &test_root)
{
    const fs::path sysv_root = test_root / "sysv-system";
    const fs::path sysv_rootfs = sysv_root / "rootfs";
    const auto sysv_plan = make_sysv_plan();
    require(run_plan(sysv_root, sysv_plan), "SysV kernel setup should write system files");
    {
        const auto read_etc = [&](const fs::path &relative)
        {
            std::ifstream input(sysv_rootfs / "etc" / relative);
            return std::string((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
        };
        require(read_etc("sysconfig/console") ==
                    "UNICODE=\"1\"\nKEYMAP=\"hu\"\nFONT=\"lat2-16\"\nLOGLEVEL=\"3\"\n",
                "SysV targets should get keymap, font, and log level in sysconfig/console");
        require(read_etc("resolv.conf") == "nameserver 1.1.1.1\nnameserver 9.9.9.9\n",
                "SysV targets should get a static resolv.conf with both DNS servers");
        require(!fs::exists(sysv_rootfs / "etc" / "systemd"),
                "SysV targets should not get systemd drop-ins");
    }
}

/// @brief Gives a SysV target the init table and the mounts its bootscripts
/// need, and a systemd target neither.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_sysv_boot_files(const fs::path &test_root)
{
    // Without /etc/inittab, sysvinit stops at "Enter runlevel:"; without the
    // /dev/shm and cgroup2 lines, the bootscripts' mountvirtfs fails the boot.
    const fs::path sysv_etc = test_root / "sysv-boot" / "rootfs" / "etc";
    require(run_plan(test_root / "sysv-boot", make_sysv_plan()),
            "SysV kernel setup should write system files");
    const std::string inittab = read_text(sysv_etc / "inittab");
    require(inittab.find("\nid:3:initdefault:\n") != std::string::npos &&
                inittab.find("\nsi::sysinit:/etc/rc.d/init.d/rc S\n") != std::string::npos &&
                inittab.find("\nl3:3:wait:/etc/rc.d/init.d/rc 3\n") != std::string::npos,
            "SysV targets should get the book's inittab with runlevel 3 as the default");
    const std::string fstab = read_text(sysv_etc / "fstab");
    require(fstab.find("\ntmpfs           /dev/shm     tmpfs    nosuid,nodev ") !=
                    std::string::npos &&
                fstab.find("\ncgroup2         /sys/fs/cgroup cgroup2 nosuid,noexec,nodev ") !=
                    std::string::npos,
            "SysV targets should get the /dev/shm and cgroup2 lines that mountvirtfs mounts");

    auto systemd_plan = make_sysv_plan();
    systemd_plan.init_system = "systemd";
    const fs::path systemd_etc = test_root / "systemd-boot" / "rootfs" / "etc";
    require(run_plan(test_root / "systemd-boot", systemd_plan),
            "systemd kernel setup should write system files");
    require(!fs::exists(systemd_etc / "inittab") &&
                read_text(systemd_etc / "fstab").find("cgroup2") == std::string::npos,
            "systemd targets should get neither the inittab nor the SysV mounts");
}

/// @brief Refuses a keymap with shell syntax.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_keymap_with_shell_syntax(const fs::path &test_root)
{
    // A keymap is sourced by the SysV console script: no shell syntax.
    auto injected = make_sysv_plan();
    injected.system.keymap = "us\"; touch /pwned; \"";
    bool refused = false;
    try
    {
        refused = !run_plan(test_root / "bad-keymap", injected);
    }
    catch (const std::runtime_error &)
    {
        refused = true;
    }
    require(refused &&
                !fs::exists(test_root / "bad-keymap" / "rootfs" / "etc" / "sysconfig" / "console"),
            "A keymap with shell syntax is refused");
}

/// @brief Replaces an etc/fstab symbolic link instead of writing through it.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_fstab_link_replaced(const fs::path &test_root)
{
    // An etc/fstab symbolic link is replaced, never written through.
    const fs::path link_root = test_root / "fstab-link";
    const fs::path victim = test_root / "host-fstab";
    std::ofstream(victim) << "host\n";
    fs::create_directories(link_root / "rootfs" / "etc");
    fs::create_symlink(victim, link_root / "rootfs" / "etc" / "fstab");
    auto linked = make_sysv_plan();
    linked.system.fstab_file = write_custom_fstab(link_root / "custom-fstab").string();
    require(run_plan(link_root, linked), "A build with an fstab link in the rootfs works");
    std::ifstream victim_input(victim);
    const std::string victim_text((std::istreambuf_iterator<char>(victim_input)), {});
    require(victim_text == "host\n" && !fs::is_symlink(link_root / "rootfs" / "etc" / "fstab"),
            "The configured fstab replaces the link instead of the host file");
}

/// @brief Keeps every system file inside the rootfs when etc itself is a link out of it.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_etc_link_confined(const fs::path &test_root)
{
    // A link at an intermediate directory (etc itself) must not lead the
    // copy, or any other target file, onto the host.
    const fs::path etc_link_root = test_root / "fstab-etc-link";
    const fs::path etc_outside = etc_link_root / "outside";
    const fs::path etc_inside = etc_link_root / "rootfs" / etc_outside.relative_path();
    fs::create_directories(etc_outside);
    // The same path inside the rootfs: the link means that one, not the host one.
    fs::create_directories(etc_inside);
    std::ofstream(etc_outside / "fstab") << "host\n";
    fs::create_symlink(etc_outside, etc_link_root / "rootfs" / "etc");
    auto etc_linked = make_sysv_plan();
    etc_linked.system.fstab_file = write_custom_fstab(etc_link_root / "custom-fstab").string();
    require(run_plan(etc_link_root, etc_linked), "A build with an etc link in the rootfs works");
    require(read_text(etc_outside / "fstab") == "host\n",
            "The host fstab must stay untouched through the etc link");
    require(!fs::exists(etc_outside / "hostname") && !fs::exists(etc_outside / "localtime"),
            "Nothing may be written onto the host through the etc link");
    require(read_text(etc_inside / "fstab") == read_text(etc_link_root / "custom-fstab"),
            "The configured fstab should land inside the rootfs");
    require(fs::is_regular_file(etc_inside / "hostname"),
            "The other system files should land inside the rootfs too");
}

/// @brief Writes DHCP and static network files for both init systems.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_network_modes(const fs::path &test_root)
{
    const auto run_network_mode =
        [&](const std::string &label, const std::string &init_system, const std::string &mode)
    {
        const fs::path root = test_root / ("network-" + label);
        auto plan = make_plan(make_system_config_trigger());
        plan.init_system = init_system;
        plan.system.network_mode = mode;
        plan.system.dns_server = "1.1.1.1";
        if (mode == "static")
        {
            plan.system.network_device = "enp1s0";
            plan.system.ip_address = "10.0.0.5";
            plan.system.gateway = "10.0.0.1";
            plan.system.secondary_dns_server = "9.9.9.9";
            plan.system.domain_name = "lan";
        }
        require(run_plan(root, plan), "Network mode setup should succeed");
        return root / "rootfs" / "etc";
    };
    {
        const fs::path etc = run_network_mode("systemd-dhcp", "systemd", "dhcp");
        require(read_text(etc / "systemd/network/10-eth-dhcp.network") ==
                    "[Match]\nName=en* eth*\n\n[Network]\nDHCP=ipv4\n\n[DHCPv4]\nUseDomains=true\n",
                "systemd DHCP should match every wired interface without a device name");
        require(!fs::exists(etc / "systemd/resolved.conf.d/50-alfs-dns.conf"),
                "DHCP mode should leave DNS to the DHCP server");
    }
    {
        const fs::path etc = run_network_mode("systemd-static", "systemd", "static");
        require(read_text(etc / "systemd/network/10-eth-static.network") ==
                    "[Match]\nName=enp1s0\n\n[Network]\nAddress=10.0.0.5/24\nGateway=10.0.0.1\n"
                    "DNS=1.1.1.1\nDNS=9.9.9.9\nDomains=lan\n",
                "systemd static networking should list the address, gateway, and DNS servers");
    }
    {
        const fs::path etc = run_network_mode("sysv-dhcp", "sysv", "dhcp");
        require(read_text(etc / "sysconfig/ifconfig.eth0") ==
                    "ONBOOT=yes\nIFACE=eth0\nSERVICE=\"dhcpcd\"\nDHCP_START=\"-b -q\"\n"
                    "DHCP_STOP=\"-k\"\n",
                "SysV DHCP should use the dhcpcd service on eth0 by default");
        require(!fs::exists(etc / "resolv.conf"), "SysV DHCP should leave resolv.conf to dhcpcd");
    }
    {
        const fs::path etc = run_network_mode("sysv-static", "sysv", "static");
        require(read_text(etc / "sysconfig/ifconfig.enp1s0") ==
                    "ONBOOT=yes\nIFACE=enp1s0\nSERVICE=ipv4-static\nIP=10.0.0.5\n"
                    "GATEWAY=10.0.0.1\nPREFIX=24\n",
                "SysV static networking should write an ipv4-static interface file");
        require(read_text(etc / "resolv.conf") ==
                    "domain lan\nnameserver 1.1.1.1\nnameserver 9.9.9.9\n",
                "SysV static networking should write resolv.conf");
    }
}
} // namespace

/// @brief Verifies the kernel configuration and system files the build writes.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a check fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-system-config");
    cases.run("configured_kernel", [&] { test_configured_kernel(temp_root); });
    cases.run("default_kernel", [&] { test_default_kernel(temp_root); });
    cases.run("invalid_kernel_config", [&] { test_invalid_kernel_config(temp_root); });
    cases.run("systemd_network", [&] { test_systemd_network(temp_root); });
    cases.run("static_ipv6", [&] { test_static_ipv6(temp_root); });
    cases.run("sysv_system_files", [&] { test_sysv_system_files(temp_root); });
    cases.run("sysv_boot_files", [&] { test_sysv_boot_files(temp_root); });
    cases.run("keymap_with_shell_syntax", [&] { test_keymap_with_shell_syntax(temp_root); });
    cases.run("fstab_link_replaced", [&] { test_fstab_link_replaced(temp_root); });
    cases.run("etc_link_confined", [&] { test_etc_link_confined(temp_root); });
    cases.run("network_modes", [&] { test_network_modes(temp_root); });

    fs::remove_all(temp_root);
    return cases.finish();
}
