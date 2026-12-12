#pragma once

#include "alfs/core/PackageNode.hpp"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace alfs::runner
{
    /// @brief Records the installed identity and provenance of one package node.
    struct InstalledPackageRecord
    {
        /// @brief Fully qualified build-plan node identifier.
        std::string node_id;
        /// @brief Human-readable package name.
        std::string name;
        /// @brief Package release version, when it can be inferred.
        std::string version;
        /// @brief Source book identifier such as `blfs` or `glfs`.
        std::string book;
        /// @brief Content hash of the package inputs used for installation.
        std::string node_hash;
        /// @brief UTC installation time in ISO-8601 form.
        std::string installed_at;
        /// @brief True when the user explicitly requested this package.
        bool explicit_install = false;
        /// @brief Build-time dependencies resolved when the package was installed.
        std::vector<std::string> dependencies;
        /// @brief Post-install (runtime) dependencies resolved at installation.
        std::vector<std::string> runtime_dependencies;
        /// @brief True when `dependencies` were recorded (false for legacy records).
        bool dependencies_recorded = false;
        /// @brief Installed members of a partially built grouped package;
        ///        empty when the whole group (or an ordinary package) is installed.
        std::vector<std::string> subpackages;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            InstalledPackageRecord, node_id, name, version, book, node_hash,
            installed_at, explicit_install, dependencies, runtime_dependencies,
            dependencies_recorded, subpackages)
    };

    /// @brief Stores target identity and all known installed package records.
    struct InstalledDatabase
    {
        /// @brief Database format version.
        int schema_version = 1;
        /// @brief Distribution name associated with the target.
        std::string distro_name;
        /// @brief Build profile associated with the target.
        std::string profile;
        /// @brief Target architecture associated with the target.
        std::string target_arch;
        /// @brief Init system associated with the target.
        std::string init_system;
        /// @brief Installed package records keyed by fully qualified node ID.
        std::map<std::string, InstalledPackageRecord> packages;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            InstalledDatabase, schema_version, distro_name, profile,
            target_arch, init_system, packages)
    };

    /// @brief Returns the installed database path within a target root filesystem.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @return `<rootfs>/var/lib/alfs/installed.json`.
    /// @throws None.
    [[nodiscard]] std::filesystem::path installed_db_path(
        const std::filesystem::path &rootfs_dir);

    /// @brief Loads installed package state, returning an empty database when absent.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @return Parsed installed database or a default empty database.
    /// @throws std::runtime_error If the existing database cannot be read or parsed.
    [[nodiscard]] InstalledDatabase load_installed_database(
        const std::filesystem::path &rootfs_dir);

    /// @brief Atomically persists installed package state inside the target rootfs.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @param db Database contents to save.
    /// @throws std::runtime_error If the directory or database file cannot be written.
    void save_installed_database(
        const std::filesystem::path &rootfs_dir,
        const InstalledDatabase &db);

    /// @brief Infers a package version from explicit metadata, its name, or primary archive.
    ///
    /// @param node Package node containing version, name, and source metadata.
    /// @return Inferred version, or an empty string when no version can be found.
    /// @throws None.
    [[nodiscard]] std::string infer_node_version(const core::PackageNode &node);
} // namespace alfs::runner
