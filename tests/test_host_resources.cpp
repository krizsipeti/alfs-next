#include "alfs/runner/HostResources.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

#include "TestSupport.hpp"

namespace
{
using namespace alfs::runner;

using alfs::test::require;

/// @brief Checks `/proc/meminfo` parsing and the usable memory with a cgroup limit.
/// @throws std::runtime_error On a wrong value.
void test_meminfo()
{
    MemoryStatus memory = parse_meminfo("MemTotal:       16303040 kB\n"
                                        "MemFree:         1000000 kB\n"
                                        "MemAvailable:   10000000 kB\n"
                                        "SwapTotal:       2097148 kB\n"
                                        "SwapFree:        2000000 kB\n");
    require(memory.total_kb == 16303040 && memory.available_kb == 10000000 &&
                memory.swap_total_kb == 2097148 && memory.swap_free_kb == 2000000,
            "meminfo fields should be read");
    require(memory.usable_kb() == 10000000, "Without a cgroup limit MemAvailable is usable");
    memory.cgroup_limit_kb = 8000000;
    memory.cgroup_used_kb = 3000000;
    require(memory.usable_kb() == 5000000, "A closer cgroup limit should lower the usable memory");
    memory.cgroup_used_kb = 9000000;
    require(memory.usable_kb() == 0, "Usable memory should never be negative");
}

/// @brief Checks the cgroup v2 file parsers.
/// @throws std::runtime_error On a wrong value.
void test_cgroup_files()
{
    require(!parse_cgroup_cpu_max("max 100000\n"), "An unlimited cpu.max has no quota");
    require(parse_cgroup_cpu_max("250000 100000\n") == 2.5, "A quota should divide by the period");
    require(!parse_cgroup_cpu_max("garbage"), "A malformed cpu.max has no quota");
    require(!parse_cgroup_bytes("max\n"), "An unlimited memory.max has no limit");
    require(parse_cgroup_bytes("8589934592\n") == 8388608, "Bytes should become KiB");
    require(parse_cgroup_path("12:cpu:/old\n0::/user.slice/session-2.scope\n") ==
                "/user.slice/session-2.scope",
            "The cgroup v2 line should give the path");
    require(parse_cgroup_path("12:cpu:/old\n").empty(), "Without cgroup v2 the path is empty");
}

/// @brief Checks finding the mount of a path, escapes, and overmounts.
/// @throws std::runtime_error On a wrong mount.
void test_find_mount()
{
    const std::string mountinfo =
        "22 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw\n"
        "30 22 0:25 / /dev/shm rw,nosuid,nodev shared:2 - tmpfs tmpfs rw\n"
        "40 22 8:17 / /mnt/lfs rw,noatime shared:3 - ext4 /dev/sdb1 rw\n"
        "41 22 8:33 / /mnt/my\\040disk rw shared:4 - vfat /dev/sdc1 rw\n"
        "42 40 0:30 / /mnt/lfs rw shared:5 - xfs /dev/sdd1 rw\n"
        "broken line\n";
    const auto root = find_mount(mountinfo, "/home/user/work");
    require(root && root->mount_point == "/" && root->major == 8 && root->minor == 2,
            "A path without its own mount lies on /");
    const auto shm = find_mount(mountinfo, "/dev/shm/alfs");
    require(shm && shm->filesystem == "tmpfs", "The deepest mount point should win");
    const auto lfs = find_mount(mountinfo, "/mnt/lfs/sources");
    require(lfs && lfs->filesystem == "xfs", "A later mount on the same point should hide one");
    const auto neighbour = find_mount(mountinfo, "/mnt/lfsx");
    require(neighbour && neighbour->mount_point == "/",
            "A mount point matches only whole path components");
    const auto spaced = find_mount(mountinfo, "/mnt/my disk/lfs");
    require(spaced && spaced->mount_point == "/mnt/my disk" && spaced->options == "rw,rw",
            "Escaped mount points should be decoded");
}

/// @brief Checks storage classification and warnings.
/// @throws std::runtime_error On a wrong kind or warning.
void test_classify_storage()
{
    MountEntry mount{
        .mount_point = "/", .filesystem = "ext4", .source = "/dev/sda2", .options = "rw,noexec,rw"};
    require(classify_storage(mount, "/sys/devices/pci0000:00/0000:00:1f.2/ata1/host0/block/sda",
                             false) == StorageKind::Ssd,
            "A non-rotating disk is an SSD");
    require(classify_storage(mount, "/sys/devices/x/ata1/block/sda", true) == StorageKind::Hdd,
            "A rotating disk is an HDD");
    require(classify_storage(mount, "/sys/devices/pci0000:00/0000:00:14.0/usb2/2-1/host6/block/sdb",
                             false) == StorageKind::Usb,
            "A disk behind USB is USB whatever it rotates");
    require(classify_storage(mount, "", std::nullopt) == StorageKind::Unknown,
            "Without a device the kind is unknown");
    mount.filesystem = "tmpfs";
    require(classify_storage(mount, "", std::nullopt) == StorageKind::Ram, "tmpfs is RAM");
    mount.filesystem = "nfs4";
    require(classify_storage(mount, "", std::nullopt) == StorageKind::Network, "NFS is network");

    mount.filesystem = "exfat";
    const auto warnings = storage_warnings(mount);
    require(warnings.size() == 2 && warnings[0].starts_with("exfat keeps no Unix owners") &&
                warnings[1].starts_with("mounted noexec"),
            "exfat and noexec should both be reported");
    mount.filesystem = "ext4";
    mount.options = "rw,relatime,rw";
    require(storage_warnings(mount).empty(), "A plain ext4 mount has no warnings");
}

/// @brief Checks the job choice against processors, configuration, and memory.
/// @throws std::runtime_error On a wrong job count.
void test_choose_package_jobs()
{
    constexpr std::int64_t kGib = std::int64_t{1024} * 1024;
    JobInputs inputs{.max_jobs = 12,
                     .usable_cpus = 12,
                     .available_kb = 14 * kGib,
                     .reserve_kb = 2 * kGib,
                     .per_job_kb = kGib / 2};
    JobDecision decision = choose_package_jobs(inputs);
    require(decision.jobs == 12 && !decision.memory_limited, "Light jobs should use every CPU");
    inputs.per_job_kb = 2 * kGib;
    decision = choose_package_jobs(inputs);
    require(decision.jobs == 6 && decision.memory_limited,
            "Heavy jobs should be limited to (14 - 2) / 2 = 6");
    inputs.available_kb = kGib;
    decision = choose_package_jobs(inputs);
    require(decision.jobs == 1 && decision.memory_limited, "At least one job should always run");
    inputs = {.max_jobs = 16,
              .usable_cpus = 4,
              .available_kb = 64 * kGib,
              .reserve_kb = 0,
              .per_job_kb = kGib};
    require(choose_package_jobs(inputs).jobs == 4, "Processors should cap the configured count");
    inputs.max_jobs = 2;
    require(choose_package_jobs(inputs).jobs == 2, "The configured count is the upper limit");

    require(estimate_job_memory_kb(1000000, 0) == 1100000,
            "A measured peak should be used with a 10% margin");
    require(estimate_job_memory_kb(0, 4500) == 2 * kGib, "A big package counts as heavy C++");
    require(estimate_job_memory_kb(0, 120) == kGib / 2, "A small package counts as light");
}

/// @brief Checks that probing the running host gives sane values.
/// @throws std::runtime_error On impossible values.
void test_probe_host()
{
    const CpuResources cpu = probe_cpu();
    require(cpu.usable >= 1 && cpu.usable <= cpu.online, "Usable CPUs should be within online");
    const MemoryStatus memory = probe_memory();
    require(memory.total_kb > 0 && memory.usable_kb() <= memory.total_kb,
            "Memory should be read from /proc/meminfo");
    const StorageInfo missing = probe_storage("/proc/does/not/exist");
    require(missing.probed == "/proc" && missing.mount.filesystem == "proc",
            "A missing directory should be examined through its deepest existing parent");
    const std::string report = format_host_resources(cpu, memory, {missing});
    require(report.starts_with("Hardware\n  CPU      ") &&
                report.find("/proc/does/not/exist: unknown, proc") != std::string::npos,
            "The report should list the CPU and each directory: " + report);
}
} // namespace

/// @brief Runs the host resources tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("meminfo", test_meminfo);
    cases.run("cgroup_files", test_cgroup_files);
    cases.run("find_mount", test_find_mount);
    cases.run("classify_storage", test_classify_storage);
    cases.run("choose_package_jobs", test_choose_package_jobs);
    cases.run("probe_host", test_probe_host);
    return cases.finish();
}
