#include "alfs/runner/BuildTreePlacement.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

using alfs::runner::BuildTreeLocation;
using alfs::runner::BuildTreePlacement;
using alfs::runner::PlacementInputs;
using alfs::runner::StorageSpeed;

constexpr std::int64_t kMiB = 1024;
constexpr std::int64_t kGiB = std::int64_t{1024} * 1024;

/// @brief Inputs of a host with 16 GiB usable memory, 8 GiB free RAM, and 100 GiB fast disk.
/// @param placement Placement mode.
/// @param tree_kb Estimated tree size.
/// @return Inputs with a 2 GiB reserve and 2 GiB for jobs.
/// @throws None.
PlacementInputs host(BuildTreePlacement placement, std::int64_t tree_kb)
{
    PlacementInputs inputs;
    inputs.placement = placement;
    inputs.tree_kb = tree_kb;
    inputs.job_memory_kb = 2 * kGiB;
    inputs.available_kb = 16 * kGiB;
    inputs.reserve_kb = 2 * kGiB;
    inputs.ram_free_kb = 8 * kGiB;
    inputs.disk_free_kb = 100 * kGiB;
    return inputs;
}

/// @brief Checks the names of placements and locations.
/// @throws std::runtime_error If a check fails.
void test_names()
{
    for (const BuildTreePlacement placement :
         {BuildTreePlacement::Sources, BuildTreePlacement::Auto, BuildTreePlacement::Ram,
          BuildTreePlacement::Disk})
        require(alfs::runner::parse_build_tree_placement(
                    alfs::runner::build_tree_placement_name(placement)) == placement,
                "every placement name parses back to its placement");
    require(!alfs::runner::parse_build_tree_placement("tmpfs"),
            "an unknown placement name is rejected");
    require(alfs::runner::build_tree_location_name(BuildTreeLocation::Ram) == "RAM",
            "the RAM location is shown as RAM");
    require(alfs::runner::build_tree_location_name(BuildTreeLocation::Disk) == "fast disk",
            "the disk location is shown as fast disk");
}

/// @brief Checks the tree size estimate: measured with margin, else the book, else 2 GiB.
/// @throws std::runtime_error If a check fails.
void test_estimate()
{
    require(alfs::runner::estimate_build_tree_kb(1000 * kMiB, 50.0) == 1100 * kMiB,
            "a measured tree gets a 10% margin");
    require(alfs::runner::estimate_build_tree_kb(0, 300.0) == 300 * kMiB,
            "without a measurement the book's estimate is used");
    require(alfs::runner::estimate_build_tree_kb(0, 0.0) == 2 * kGiB,
            "without any estimate a tree is taken to need 2 GiB");
}

/// @brief Checks RAM, fast disk, and sources choices and their reasons.
/// @throws std::runtime_error If a check fails.
void test_choice()
{
    require(alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Sources, kGiB))
                    .location == BuildTreeLocation::Sources,
            "the sources placement keeps the tree in sources");

    // 1 GiB fits in RAM (1.25 GiB with margin).
    const auto small =
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Auto, kGiB));
    require(small.location == BuildTreeLocation::Ram && small.reason.find("1280 MiB") == 1,
            "a 1 GiB tree goes to RAM, its reason naming 1280 MiB with the margin");

    // 7 GiB is 8.75 GiB with margin: more than RAM has free, so the fast disk.
    const auto large =
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Auto, 7 * kGiB));
    require(large.location == BuildTreeLocation::Disk &&
                large.reason.find("free in RAM") != std::string::npos,
            "a 7 GiB tree goes to the fast disk since RAM has too little free");

    // Fits in /dev/shm, but not next to the jobs and the reserve.
    PlacementInputs tight = host(BuildTreePlacement::Ram, 4 * kGiB);
    tight.available_kb = 7 * kGiB;
    const auto no_memory = alfs::runner::choose_build_tree_location(tight);
    require(no_memory.location == BuildTreeLocation::Sources &&
                no_memory.reason.find("of memory left after the reserve") != std::string::npos,
            "ram keeps sources when the jobs and the reserve leave too little memory");

    // `ram` never takes the disk; `disk` never takes RAM.
    require(alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Ram, 20 * kGiB))
                    .location == BuildTreeLocation::Sources,
            "ram never takes the fast disk");
    require(
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Disk, kGiB)).location ==
            BuildTreeLocation::Disk,
        "disk never takes RAM");

    PlacementInputs no_disk = host(BuildTreePlacement::Disk, kGiB);
    no_disk.disk_free_kb.reset();
    const auto missing = alfs::runner::choose_build_tree_location(no_disk);
    require(missing.location == BuildTreeLocation::Sources &&
                missing.reason.find("no fast disk configured") != std::string::npos,
            "disk without a configured fast disk keeps sources, saying why");

    // Auto keeps the sources directory when the fast disk is not measured faster.
    PlacementInputs slow_disk = host(BuildTreePlacement::Auto, 20 * kGiB);
    slow_disk.sources_speed = StorageSpeed{.seconds = 1.0};
    slow_disk.disk_speed = StorageSpeed{.seconds = 0.9};
    require(alfs::runner::choose_build_tree_location(slow_disk).location ==
                BuildTreeLocation::Sources,
            "auto keeps sources when the fast disk is not measured faster");
    slow_disk.disk_speed = StorageSpeed{.seconds = 0.2};
    require(alfs::runner::choose_build_tree_location(slow_disk).location == BuildTreeLocation::Disk,
            "auto takes a fast disk measured faster");
    // `disk` was asked for explicitly: the measurement does not matter.
    slow_disk.placement = BuildTreePlacement::Disk;
    slow_disk.disk_speed = StorageSpeed{.seconds = 5.0};
    require(alfs::runner::choose_build_tree_location(slow_disk).location == BuildTreeLocation::Disk,
            "an explicit disk placement ignores the measurement");

    PlacementInputs kept = host(BuildTreePlacement::Auto, kGiB);
    kept.pinned_to_sources = true;
    require(alfs::runner::choose_build_tree_location(kept).location == BuildTreeLocation::Sources,
            "a tree pinned to sources stays there");
}

/// @brief Checks the benchmark and the tree size measurement on a scratch directory.
/// @throws std::runtime_error If a check fails.
void test_measurements()
{
    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-test-build-tree");
    std::filesystem::create_directories(directory / "tree" / "sub");
    std::ofstream(directory / "tree" / "a") << std::string(4096, 'a');
    std::ofstream(directory / "tree" / "sub" / "b") << std::string(8192, 'b');
    std::filesystem::create_symlink(directory / "tree" / "a", directory / "tree" / "link");
    require(alfs::runner::directory_size_kb(directory / "tree") == 12,
            "directory_size_kb counts the files but not the symbolic link");
    require(alfs::runner::directory_size_kb(directory / "missing") == 0,
            "a missing directory has size 0");

    const auto speed = alfs::runner::measure_storage_speed(directory, std::uint64_t{1} << 20U, 8);
    require(speed && speed->seconds > 0.0 && speed->sequential_mib_s > 0.0 &&
                speed->files_per_second > 0.0,
            "the storage benchmark measures positive speeds");
    require(alfs::runner::format_storage_speed(*speed).find(" MiB/s, ") != std::string::npos,
            "the speed is shown in MiB/s");
    // The benchmark leaves nothing behind.
    std::size_t entries = 0;
    for ([[maybe_unused]] const auto &entry : std::filesystem::directory_iterator(directory))
        ++entries;
    require(entries == 1, "the benchmark leaves nothing behind");
    require(!alfs::runner::measure_storage_speed(directory / "missing"),
            "a missing directory cannot be measured");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the tree directory key (stable, per rootfs path, trailing slash ignored) and
///        the RAM and disk tree directories built from it.
/// @throws std::runtime_error If a check fails.
void test_tree_directories()
{
    const std::string key = alfs::runner::rootfs_tree_key("/mnt/lfs");
    require(key.starts_with("rootfs-") && key.size() == 23,
            "the rootfs tree key is rootfs- and 16 hexadecimal digits");
    require(key == alfs::runner::rootfs_tree_key("/mnt/lfs/"),
            "a trailing slash leaves the tree key unchanged");
    require(key == alfs::runner::rootfs_tree_key("/mnt/./lfs"),
            "a . component leaves the tree key unchanged");
    require(key != alfs::runner::rootfs_tree_key("/mnt/lfs2"),
            "another rootfs gets another tree key");
    require(alfs::runner::ram_build_tree_directory("/dev/shm", "/mnt/lfs") ==
                std::filesystem::path("/dev/shm") / ("alfs-next-" + std::to_string(::geteuid())) /
                    key,
            "the RAM tree directory is per user and rootfs below the RAM directory");
    require(alfs::runner::disk_build_tree_directory("/fast", "/mnt/lfs") ==
                std::filesystem::path("/fast/alfs-next-trees") / key,
            "the disk tree directory is below alfs-next-trees on the fast disk");
}
} // namespace

/// @brief Verifies the build tree placement decision and its measurements.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("tree_directories", test_tree_directories);
    cases.run("names", test_names);
    cases.run("estimate", test_estimate);
    cases.run("choice", test_choice);
    cases.run("measurements", test_measurements);
    return cases.finish();
}
