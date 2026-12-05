#pragma once
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include <filesystem>

namespace alfs::runner
{
    /// @brief A build-végrehajtás útvonalait és inkrementális futtatási kapcsolóit tárolja.
    struct BuildOptions
    {
        std::filesystem::path rootfs_dir = "/mnt/lfs";
        std::filesystem::path sources_dir = "/mnt/lfs/sources";
        std::filesystem::path output_file = "./alfs-rootfs.tar.zst";
        std::filesystem::path log_dir = "./logs";
        int jobs = 4;
        bool run_tests = false;
        bool dry_run = false;
        bool resume = false;
        bool cascade_rebuild = true;
    };

    /// @brief Build-tervet hajt végre izolált csomag- és rendszerkörnyezetben.
    class Executor
    {
    public:
        explicit Executor(BuildOptions opts);

        /// @brief Ellenőrzi a tervet, folytatja a csomag-checkpointokat és elkészíti az artifactot.
        ///
        /// @param plan A végrehajtandó build-terv.
        /// @return Igaz, ha minden build-lépés és a végső export sikerült.
        /// @throws std::runtime_error Hibás checkpoint, terv vagy fájlrendszer-művelet esetén.
        bool execute_plan(const core::BuildPlan &plan);

    private:
        BuildOptions opts_;
        NamespaceJail jail_;
    };
} // namespace alfs::runner
