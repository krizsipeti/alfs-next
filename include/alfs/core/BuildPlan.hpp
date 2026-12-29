#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SystemConfig.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace alfs::core
{

/// @brief Stores execution order, global build configuration, and package nodes.
struct BuildPlan
{
    std::string schema_version = "3.0.0";
    std::string distro_name = "custom-lfs";
    std::string profile = "lfs";
    std::string target_arch = "x86_64";
    std::string init_system = "systemd";
    std::string host_requirements_book;
    std::string host_requirements_script;
    std::vector<std::string> bootstrap_layout_commands;
    std::string host_cross_env_script;
    std::vector<std::string> chroot_setup_commands;
    SystemConfig system;
    std::map<std::string, std::string> book_revisions;
    std::vector<std::string> execution_order;
    std::map<std::string, PackageNode> nodes;
    std::vector<std::string> warnings;
    /// @brief `plan_config_hash` of the configuration the plan was made from; empty in old plans.
    std::string config_hash;
    /// @brief `plan_distro_hash` of the configuration without its custom packages; empty in
    ///        old plans, which hashed the custom packages into `config_hash`.
    std::string distro_hash;
    /// @brief Hash of the custom packages file and its lock alone (core::plan_custom_hash());
    ///        empty in old plans, which hashed it into `config_hash`.
    std::string custom_hash;
    /// @brief `plan_rules_hash` of `rule_files`; empty in old plans.
    std::string rules_hash;
    /// @brief Rule files the plan was resolved with, as given to `plan`.
    std::vector<std::string> rule_files;

    /// @brief Sums the estimated SBU values for nodes in execution order.
    ///
    /// @return Total estimated Standard Build Units for this plan.
    /// @throws std::out_of_range If execution order references a missing node.
    [[nodiscard]] double total_estimated_sbu() const;

    /// @brief Sums the estimated disk space for nodes in execution order.
    ///
    /// @return Total estimated installed disk space in megabytes.
    /// @throws std::out_of_range If execution order references a missing node.
    [[nodiscard]] double total_estimated_disk_mb() const;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BuildPlan, schema_version, distro_name, profile,
                                                target_arch, init_system, host_requirements_book,
                                                host_requirements_script, bootstrap_layout_commands,
                                                host_cross_env_script, chroot_setup_commands,
                                                system, book_revisions, execution_order, nodes,
                                                warnings, config_hash, distro_hash, custom_hash,
                                                rules_hash, rule_files)
};

/// @brief Saves a directory-based build plan as a manifest and numbered node files.
///
/// @param plan Build plan with execution order to save.
/// @param path Output directory for the build plan.
/// @throws std::runtime_error If the directory or plan file cannot be written.
void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path);

/// @brief Loads a build plan from a directory manifest and node files.
///
/// @param path Directory containing the build plan.
/// @return Fully restored build plan.
/// @throws std::runtime_error If the manifest or a node file is invalid or missing.
BuildPlan load_build_plan(const std::filesystem::path &path);

} // namespace alfs::core
