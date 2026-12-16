#include "alfs/runner/BuildTreePlacement.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <unistd.h>

namespace
{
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
/// @throws None.
void test_names()
{
    for (const BuildTreePlacement placement :
         {BuildTreePlacement::Sources, BuildTreePlacement::Auto, BuildTreePlacement::Ram,
          BuildTreePlacement::Disk})
        assert(alfs::runner::parse_build_tree_placement(
                   alfs::runner::build_tree_placement_name(placement)) == placement);
    assert(!alfs::runner::parse_build_tree_placement("tmpfs"));
    assert(alfs::runner::build_tree_location_name(BuildTreeLocation::Ram) == "RAM");
    assert(alfs::runner::build_tree_location_name(BuildTreeLocation::Disk) == "fast disk");
}

/// @brief Checks the tree size estimate: measured with margin, else the book, else 2 GiB.
/// @throws None.
void test_estimate()
{
    assert(alfs::runner::estimate_build_tree_kb(1000 * kMiB, 50.0) == 1100 * kMiB);
    assert(alfs::runner::estimate_build_tree_kb(0, 300.0) == 300 * kMiB);
    assert(alfs::runner::estimate_build_tree_kb(0, 0.0) == 2 * kGiB);
}

/// @brief Checks RAM, fast disk, and sources choices and their reasons.
/// @throws None.
void test_choice()
{
    assert(alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Sources, kGiB))
               .location == BuildTreeLocation::Sources);

    // 1 GiB fits in RAM (1.25 GiB with margin).
    const auto small =
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Auto, kGiB));
    assert(small.location == BuildTreeLocation::Ram && small.reason.find("1280 MiB") == 1);

    // 7 GiB is 8.75 GiB with margin: more than RAM has free, so the fast disk.
    const auto large =
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Auto, 7 * kGiB));
    assert(large.location == BuildTreeLocation::Disk &&
           large.reason.find("free in RAM") != std::string::npos);

    // Fits in /dev/shm, but not next to the jobs and the reserve.
    PlacementInputs tight = host(BuildTreePlacement::Ram, 4 * kGiB);
    tight.available_kb = 7 * kGiB;
    const auto no_memory = alfs::runner::choose_build_tree_location(tight);
    assert(no_memory.location == BuildTreeLocation::Sources &&
           no_memory.reason.find("of memory left after the reserve") != std::string::npos);

    // `ram` never takes the disk; `disk` never takes RAM.
    assert(alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Ram, 20 * kGiB))
               .location == BuildTreeLocation::Sources);
    assert(
        alfs::runner::choose_build_tree_location(host(BuildTreePlacement::Disk, kGiB)).location ==
        BuildTreeLocation::Disk);

    PlacementInputs no_disk = host(BuildTreePlacement::Disk, kGiB);
    no_disk.disk_free_kb.reset();
    const auto missing = alfs::runner::choose_build_tree_location(no_disk);
    assert(missing.location == BuildTreeLocation::Sources &&
           missing.reason.find("no fast disk configured") != std::string::npos);

    // Auto keeps the sources directory when the fast disk is not measured faster.
    PlacementInputs slow_disk = host(BuildTreePlacement::Auto, 20 * kGiB);
    slow_disk.sources_speed = StorageSpeed{.seconds = 1.0};
    slow_disk.disk_speed = StorageSpeed{.seconds = 0.9};
    assert(alfs::runner::choose_build_tree_location(slow_disk).location ==
           BuildTreeLocation::Sources);
    slow_disk.disk_speed = StorageSpeed{.seconds = 0.2};
    assert(alfs::runner::choose_build_tree_location(slow_disk).location == BuildTreeLocation::Disk);
    // `disk` was asked for explicitly: the measurement does not matter.
    slow_disk.placement = BuildTreePlacement::Disk;
    slow_disk.disk_speed = StorageSpeed{.seconds = 5.0};
    assert(alfs::runner::choose_build_tree_location(slow_disk).location == BuildTreeLocation::Disk);

    PlacementInputs kept = host(BuildTreePlacement::Auto, kGiB);
    kept.pinned_to_sources = true;
    assert(alfs::runner::choose_build_tree_location(kept).location == BuildTreeLocation::Sources);
}

/// @brief Checks the benchmark and the tree size measurement on a scratch directory.
/// @throws None.
void test_measurements()
{
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("alfs-test-build-tree-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory / "tree" / "sub");
    std::ofstream(directory / "tree" / "a") << std::string(4096, 'a');
    std::ofstream(directory / "tree" / "sub" / "b") << std::string(8192, 'b');
    std::filesystem::create_symlink(directory / "tree" / "a", directory / "tree" / "link");
    assert(alfs::runner::directory_size_kb(directory / "tree") == 12);
    assert(alfs::runner::directory_size_kb(directory / "missing") == 0);

    const auto speed = alfs::runner::measure_storage_speed(directory, std::uint64_t{1} << 20U, 8);
    assert(speed && speed->seconds > 0.0 && speed->sequential_mib_s > 0.0 &&
           speed->files_per_second > 0.0);
    assert(alfs::runner::format_storage_speed(*speed).find(" MiB/s, ") != std::string::npos);
    // The benchmark leaves nothing behind.
    std::size_t entries = 0;
    for ([[maybe_unused]] const auto &entry : std::filesystem::directory_iterator(directory))
        ++entries;
    assert(entries == 1);
    assert(!alfs::runner::measure_storage_speed(directory / "missing"));
    std::filesystem::remove_all(directory);
}
} // namespace

/// @brief Verifies the build tree placement decision and its measurements.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    {
        // The tree directory key: stable, per rootfs path, trailing slash ignored.
        const std::string key = alfs::runner::rootfs_tree_key("/mnt/lfs");
        assert(key.starts_with("rootfs-") && key.size() == 23);
        assert(key == alfs::runner::rootfs_tree_key("/mnt/lfs/"));
        assert(key == alfs::runner::rootfs_tree_key("/mnt/./lfs"));
        assert(key != alfs::runner::rootfs_tree_key("/mnt/lfs2"));
        assert(alfs::runner::ram_build_tree_directory("/dev/shm", "/mnt/lfs") ==
               std::filesystem::path("/dev/shm") /
                   ("alfs-next-" + std::to_string(::geteuid())) / key);
        assert(alfs::runner::disk_build_tree_directory("/fast", "/mnt/lfs") ==
               std::filesystem::path("/fast/alfs-next-trees") / key);
    }

    test_names();
    test_estimate();
    test_choice();
    test_measurements();
    std::cout << "All build tree placement tests passed!\n";
    return 0;
}
