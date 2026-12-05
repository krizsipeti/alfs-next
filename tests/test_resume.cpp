#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/Executor.hpp"
#include "test_chroot_environment.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
    /// @brief A sikertelen tesztfeltételhez értelmezhető hibát rendel.
    ///
    /// @param condition A vizsgált feltétel.
    /// @param message A feltételhez tartozó hibaleírás.
    /// @throws std::runtime_error Ha a feltétel hamis.
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    /// @brief Ideiglenes build-könyvtárakat takarít el a teszt végén.
    struct TemporaryDirectory
    {
        std::filesystem::path path;

        /// @brief Létrehozza az egyedi ideiglenes tesztkönyvtárat.
        TemporaryDirectory()
        {
            path = std::filesystem::temp_directory_path() /
                   ("alfs-next-resume-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            std::filesystem::create_directories(path);
        }

        /// @brief Hibamentesen eltávolítja a tesztkönyvtárat.
        ~TemporaryDirectory()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    };

    /// @brief Érvényesített futtatási tervet készít a tesztcsomagokból.
    ///
    /// @param entries Csomópontazonosító és build-parancs párok.
    /// @return Az adott sorrendű, minimális build-terv.
    alfs::core::BuildPlan make_plan(
        const std::vector<std::pair<std::string, std::string>> &entries)
    {
        alfs::core::BuildPlan plan;
        plan.host_requirements_book = "lfs";
        plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
        for (const auto &[node_id, command] : entries)
        {
            alfs::core::PackageNode node;
            node.node_id = node_id;
            node.name = node_id;
            node.context = alfs::core::ExecContext::HostCrossUser;
            node.steps.push_back({alfs::core::CommandRole::Build, {command}, false});
            plan.execution_order.push_back(node_id);
            plan.nodes.emplace(node_id, std::move(node));
        }
        return plan;
    }

    /// @brief BuildOptions értékeit egy izolált tesztkönyvtárra állítja.
    ///
    /// @param directory A teszt számára fenntartott könyvtár.
    /// @return Az izolált rootfs-, sources-, log- és kimeneti útvonalakat tartalmazó opciók.
    alfs::runner::BuildOptions make_options(const std::filesystem::path &directory)
    {
        alfs::runner::BuildOptions options;
        options.rootfs_dir = directory / "rootfs";
        options.sources_dir = options.rootfs_dir / "sources";
        options.log_dir = directory / "logs";
        options.output_file = directory / "rootfs.tar.zst";
        std::filesystem::create_directories(options.rootfs_dir);
        test_helpers::prepare_chroot_bash(options.rootfs_dir);
        return options;
    }

    /// @brief Végrehajt egy tervet és visszaadja a stdout naplót.
    ///
    /// @param options A végrehajtási és resume beállítások.
    /// @param plan A végrehajtandó terv.
    /// @return A sikerességi jelző és a build stdout kimenete.
    /// @throws std::runtime_error Ha a végrehajtó tervhibát vagy checkpoint-hibát talál.
    std::pair<bool, std::string> run_build(
        const alfs::runner::BuildOptions &options,
        const alfs::core::BuildPlan &plan)
    {
        std::ostringstream captured;
        std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
        bool succeeded = false;
        try
        {
            alfs::runner::Executor executor(options);
            succeeded = executor.execute_plan(plan);
        }
        catch (...)
        {
            std::cout.rdbuf(original);
            throw;
        }
        std::cout.rdbuf(original);
        return {succeeded, captured.str()};
    }

    /// @brief Megerősíti, hogy a kimeneti log tartalmazza a kért node-állapotot.
    ///
    /// @param output A végrehajtó stdout kimenete.
    /// @param status A várt státusz, például SKIP vagy REBUILD.
    /// @param node_id A csomópont azonosítója.
    /// @throws std::runtime_error Ha a státuszsor hiányzik.
    void require_status(
        const std::string &output,
        const std::string &status,
        const std::string &node_id)
    {
        const std::string spacing = status == "SKIP" ? "  " : " ";
        require(output.find("[" + status + "]" + spacing + node_id) != std::string::npos,
                ("Expected " + status + " for " + node_id).c_str());
    }

    /// @brief Ellenőrzi a stabil hash-eket és az újragenerált könyvtáras terv átugrását.
    void test_regenerated_plan_skips_unchanged_nodes()
    {
        TemporaryDirectory temporary;
        auto options = make_options(temporary.path);
        auto plan = make_plan({
            {"test:first", "printf first >> \"$LFS/build-log\""},
            {"test:second", "printf second >> \"$LFS/build-log\""}});
        const auto plan_directory = temporary.path / "build-plan";
        alfs::core::save_build_plan(plan, plan_directory);
        const std::string first_hash = plan.nodes.at("test:first").compute_node_hash();
        alfs::core::save_build_plan(plan, plan_directory);
        auto regenerated = alfs::core::load_build_plan(plan_directory);
        require(std::filesystem::is_regular_file(plan_directory / "manifest.json"),
                "Plan output should contain a manifest");
        require(std::filesystem::is_regular_file(
                    plan_directory / "nodes" / "0001-test-first.json"),
                "Plan output should contain numbered node files");
        nlohmann::json manifest;
        {
            std::ifstream manifest_file(plan_directory / "manifest.json");
            manifest_file >> manifest;
        }
        require(manifest["node_ids"] ==
                    nlohmann::json::array({"test:first", "test:second"}) &&
                    manifest["init_system"] == "systemd" &&
                    manifest["target_arch"] == "x86_64" &&
                    manifest["host_requirements_script"] ==
                        regenerated.host_requirements_script,
                "Plan manifest should retain ordered ids and global build metadata");
        require(regenerated.nodes.at("test:first").compute_node_hash() == first_hash,
                "Re-saving a plan should preserve package hashes");

        const auto initial = run_build(options, regenerated);
        require(initial.first, "Initial build should succeed");
        nlohmann::json checkpoint;
        {
            std::ifstream checkpoint_file(options.log_dir / "build-state.json");
            checkpoint_file >> checkpoint;
        }
        require(checkpoint["packages"]["test:first"]["status"] == "completed" &&
                    checkpoint["packages"]["test:first"]["node_hash"].is_string() &&
                    checkpoint["packages"]["test:first"]["run_tests"] == false,
                "Checkpoint should retain per-node status, hash, and test setting");
        options.resume = true;
        const auto resumed = run_build(options, alfs::core::load_build_plan(plan_directory));
        require(resumed.first, "Unchanged regenerated plan should resume");
        require_status(resumed.second, "SKIP", "test:first");
        require_status(resumed.second, "SKIP", "test:second");
    }

    /// @brief Ellenőrzi a változott csomag rebuildjét és az új node beszúrásának hatását.
    void test_changed_and_inserted_nodes_rebuild_correctly()
    {
        TemporaryDirectory temporary;
        auto options = make_options(temporary.path);
        auto original = make_plan({
            {"test:first", "printf first >> \"$LFS/build-log\""},
            {"test:consumer", "printf consumer >> \"$LFS/build-log\""},
            {"test:last", "printf last >> \"$LFS/build-log\""}});
        original.nodes.at("test:consumer").resolved_dependencies = {"test:first"};
        original.nodes.at("test:last").resolved_dependencies = {"test:consumer"};
        require(run_build(options, original).first, "Initial dependency build should succeed");
        options.resume = true;

        auto changed = original;
        changed.nodes.at("test:consumer").steps[0].commands[0] =
            "printf changed-consumer >> \"$LFS/build-log\"";
        const auto changed_result = run_build(options, changed);
        require(changed_result.first, "Changed package should rebuild successfully");
        require_status(changed_result.second, "SKIP", "test:first");
        require_status(changed_result.second, "REBUILD", "test:consumer");
        require_status(changed_result.second, "REBUILD", "test:last");

        auto inserted = make_plan({
            {"test:first", "printf first >> \"$LFS/build-log\""},
            {"test:inserted", "printf inserted >> \"$LFS/build-log\""},
            {"test:consumer", "printf changed-consumer >> \"$LFS/build-log\""},
            {"test:last", "printf last >> \"$LFS/build-log\""}});
        inserted.nodes.at("test:inserted").resolved_dependencies = {"test:first"};
        inserted.nodes.at("test:consumer").resolved_dependencies = {"test:inserted"};
        inserted.nodes.at("test:last").resolved_dependencies = {"test:consumer"};
        const auto inserted_result = run_build(options, inserted);
        require(inserted_result.first, "Plan with inserted package should build");
        require_status(inserted_result.second, "SKIP", "test:first");
        require_status(inserted_result.second, "BUILD", "test:inserted");
        require_status(inserted_result.second, "REBUILD", "test:consumer");
        require_status(inserted_result.second, "REBUILD", "test:last");
    }

    /// @brief Ellenőrzi, hogy a kaszkád alapértelmezésben működik és kikapcsolható.
    void test_cascade_can_be_disabled()
    {
        TemporaryDirectory temporary;
        auto options = make_options(temporary.path);
        auto plan = make_plan({
            {"test:first", "printf first >> \"$LFS/build-log\""},
            {"test:second", "printf second >> \"$LFS/build-log\""},
            {"test:third", "printf third >> \"$LFS/build-log\""}});
        plan.nodes.at("test:second").resolved_dependencies = {"test:first"};
        plan.nodes.at("test:third").resolved_dependencies = {"test:second"};
        require(run_build(options, plan).first, "Initial cascade test build should succeed");
        options.resume = true;

        auto changed = plan;
        changed.nodes.at("test:first").steps[0].commands[0] =
            "printf changed-first >> \"$LFS/build-log\"";
        options.cascade_rebuild = false;
        const auto uncascaded = run_build(options, changed);
        require(uncascaded.first, "Build without dependency cascade should succeed");
        require_status(uncascaded.second, "REBUILD", "test:first");
        require_status(uncascaded.second, "SKIP", "test:second");
        require_status(uncascaded.second, "SKIP", "test:third");

        const auto restored = run_build(options, plan);
        require(restored.first, "Restoring the original node should succeed");
        require_status(restored.second, "REBUILD", "test:first");

        options.cascade_rebuild = true;
        const auto cascaded = run_build(options, changed);
        require(cascaded.first, "Build with dependency cascade should succeed");
        require_status(cascaded.second, "REBUILD", "test:first");
        require_status(cascaded.second, "REBUILD", "test:second");
        require_status(cascaded.second, "REBUILD", "test:third");
    }

    /// @brief Ellenőrzi, hogy a tesztfuttatás engedélyezése újrafuttatja a csomagot.
    void test_enabling_tests_rebuilds_completed_node()
    {
        TemporaryDirectory temporary;
        auto options = make_options(temporary.path);
        auto plan = make_plan({{"test:tests",
                                "touch \"$LFS/test-suite-ran\""}});
        auto &node = plan.nodes.at("test:tests");
        node.steps.clear();
        node.steps.push_back({
            alfs::core::CommandRole::Test,
            {"touch \"$LFS/test-suite-ran\""},
            false});
        require(run_build(options, plan).first,
                "Build with tests disabled should succeed");
        require(!std::filesystem::exists(options.rootfs_dir / "test-suite-ran"),
                "Test commands should remain disabled by default");

        options.resume = true;
        options.run_tests = true;
        const auto resumed = run_build(options, plan);
        require(resumed.first, "Enabling package tests should resume successfully");
        require_status(resumed.second, "REBUILD", "test:tests");
        require(std::filesystem::exists(options.rootfs_dir / "test-suite-ran"),
                "Enabling tests should execute the package test command");
    }

    /// @brief Ellenőrzi a grouped recipe sikertelen alcsomagjától történő folytatást.
    void test_grouped_recipe_retries_failed_suffix()
    {
        TemporaryDirectory temporary;
        auto options = make_options(temporary.path);
        std::ofstream fail_marker(options.rootfs_dir / "fail-once");
        fail_marker << "fail exactly once\n";
        fail_marker.close();

        auto plan = make_plan({{"test:group",
                                "printf unused >> \"$LFS/build-log\""}});
        auto &group = plan.nodes.at("test:group");
        group.steps.clear();
        group.steps.push_back({
            alfs::core::CommandRole::Build,
            {"printf one >> \"$LFS/build-log\""},
            false,
            "package:one"});
        group.steps.push_back({
            alfs::core::CommandRole::Build,
            {"if [ -e \"$LFS/fail-once\" ]; then rm \"$LFS/fail-once\"; exit 1; fi; printf two >> \"$LFS/build-log\""},
            false,
            "package:two"});
        group.steps.push_back({
            alfs::core::CommandRole::Build,
            {"printf three >> \"$LFS/build-log\""},
            false,
            "package:three"});

        require(!run_build(options, plan).first,
                "Initial grouped recipe should stop at the deliberate failure");
        nlohmann::json checkpoint;
        {
            std::ifstream checkpoint_file(options.log_dir / "build-state.json");
            checkpoint_file >> checkpoint;
        }
        require(checkpoint["packages"]["test:group"]["subpackages"]
                                 ["package:one"]["status"] == "completed" &&
                    checkpoint["packages"]["test:group"]["subpackages"]
                                 ["package:two"]["status"] == "failed",
                "Grouped recipe checkpoint should retain per-subpackage hashes and statuses");
        options.resume = true;
        const auto resumed = run_build(options, plan);
        require(resumed.first, "Grouped recipe should resume successfully");
        require(resumed.second.find("[SKIP]  test:group/package:one") != std::string::npos,
                "Completed grouped subpackages should be skipped");
        require(resumed.second.find("[SKIP]  test:group/package:two") == std::string::npos,
                "Failed grouped subpackages must be retried");
        require(resumed.second.find("[SKIP]  test:group/package:three") == std::string::npos,
                "Subpackages after the failed one must be rebuilt");
    }
}

/// @brief Lefuttatja a csomagszintű resume és függőségi kaszkád tesztjeit.
///
/// @return Sikeres tesztfutáskor 0.
int main()
{
    test_regenerated_plan_skips_unchanged_nodes();
    test_changed_and_inserted_nodes_rebuild_correctly();
    test_cascade_can_be_disabled();
    test_enabling_tests_rebuilds_completed_node();
    test_grouped_recipe_retries_failed_suffix();
    std::cout << "Build resume test passed!\n";
    return 0;
}
