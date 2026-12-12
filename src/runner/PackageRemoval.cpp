#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Creates the executor's filename component for a node ID.
        ///
        /// @param node_id Package identifier to sanitize.
        /// @return Identifier with every character except [A-Za-z0-9_-] replaced by '-'.
        /// @throws None.
        std::string sanitize_node_id(std::string_view node_id)
        {
            std::string result;
            result.reserve(node_id.size());
            for (const unsigned char character : node_id)
            {
                result.push_back(std::isalnum(character) != 0 ||
                                         character == '-' || character == '_'
                                     ? static_cast<char>(character)
                                     : '-');
            }
            return result.empty() ? "package" : result;
        }

        /// @brief Tells whether an installed record belongs to the LFS/MLFS base.
        ///
        /// @param record Installed package record.
        /// @return True for base-system packages.
        /// @throws None.
        bool is_base_record(const InstalledPackageRecord &record)
        {
            return record.book == "lfs" || record.book == "mlfs" ||
                   record.node_id.starts_with("lfs:") ||
                   record.node_id.starts_with("mlfs:");
        }

        /// @brief Tells whether one record needs another package.
        ///
        /// @param record Potential dependent.
        /// @param dependency Fully qualified dependency node ID.
        /// @return True when @p dependency is a recorded build or runtime dependency.
        /// @throws None.
        bool record_needs(const InstalledPackageRecord &record,
                          const std::string &dependency)
        {
            return std::find(record.dependencies.begin(), record.dependencies.end(),
                             dependency) != record.dependencies.end() ||
                   std::find(record.runtime_dependencies.begin(),
                             record.runtime_dependencies.end(),
                             dependency) != record.runtime_dependencies.end();
        }

        /// @brief Removes a package entry from the resume checkpoint, if present.
        ///
        /// @param log_dir Build log directory containing build-state.json.
        /// @param node_id Package to forget.
        /// @throws std::runtime_error If the checkpoint cannot be parsed or rewritten.
        void forget_checkpoint_entry(const std::filesystem::path &log_dir,
                                     const std::string &node_id)
        {
            const std::filesystem::path checkpoint = log_dir / "build-state.json";
            if (!std::filesystem::exists(checkpoint))
                return;
            nlohmann::json state;
            {
                std::ifstream input(checkpoint);
                if (!input)
                    throw std::runtime_error("Cannot read build checkpoint: " +
                                             checkpoint.string());
                input >> state;
            }
            if (!state.is_object() || !state.contains("packages") ||
                !state["packages"].is_object() || !state["packages"].contains(node_id))
                return;
            state["packages"].erase(node_id);

            const std::filesystem::path temporary =
                checkpoint.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid()));
            {
                std::ofstream output(temporary, std::ios::trunc);
                if (!output)
                    throw std::runtime_error("Cannot write build checkpoint: " +
                                             temporary.string());
                output << state.dump(2) << '\n';
                if (!output)
                    throw std::runtime_error("Failed while writing build checkpoint: " +
                                             temporary.string());
            }
            std::error_code error;
            std::filesystem::rename(temporary, checkpoint, error);
            if (error)
            {
                std::error_code cleanup;
                std::filesystem::remove(temporary, cleanup);
                throw std::runtime_error("Unable to update build checkpoint: " +
                                         error.message());
            }
        }
    } // namespace

    std::filesystem::path package_manifest_path(
        const std::filesystem::path &log_dir,
        std::string_view node_id)
    {
        return log_dir / "manifests" / (sanitize_node_id(node_id) + ".json");
    }

    RemovalPlan plan_package_removal(
        const InstalledDatabase &database,
        const std::vector<std::string> &requested,
        const RemovalOptions &options)
    {
        RemovalPlan plan;
        if (requested.empty())
            throw std::runtime_error("No packages were given to remove.");

        std::set<std::string> removal;
        for (const std::string &node_id : requested)
        {
            const auto record = database.packages.find(node_id);
            if (record == database.packages.end())
                throw std::runtime_error(
                    "Package " + node_id + " is not recorded as installed in " +
                    installed_db_path(options.rootfs_dir).string() + ".");
            if (is_base_record(record->second) && !options.force)
                throw std::runtime_error(
                    "Refusing to remove base-system package " + node_id +
                    "; pass --force if you really mean it.");
            removal.insert(node_id);
        }

        const bool legacy_records = std::any_of(
            database.packages.begin(), database.packages.end(),
            [](const auto &entry)
            { return !entry.second.dependencies_recorded; });
        if (legacy_records)
            plan.warnings.push_back(
                "Some installed records predate dependency tracking; reverse "
                "dependencies of those packages cannot be checked.");

        // Reverse dependencies: add them (recursive) or report them as blockers.
        for (bool grew = true; grew;)
        {
            grew = false;
            for (const auto &[node_id, record] : database.packages)
            {
                if (removal.count(node_id))
                    continue;
                for (const std::string &target : std::vector<std::string>(
                         removal.begin(), removal.end()))
                {
                    if (!record_needs(record, target))
                        continue;
                    if (options.recursive && (!is_base_record(record) || options.force))
                    {
                        removal.insert(node_id);
                        plan.cascaded.push_back(node_id);
                        grew = true;
                        break;
                    }
                    auto &dependents = plan.blockers[target];
                    if (std::find(dependents.begin(), dependents.end(), node_id) ==
                        dependents.end())
                        dependents.push_back(node_id);
                }
            }
            if (grew)
                plan.blockers.clear();
        }
        if (!plan.blockers.empty() && !options.force)
        {
            std::string message = "Other installed packages still need the packages to remove:";
            for (const auto &[target, dependents] : plan.blockers)
            {
                message += "\n  " + target + " <- ";
                for (std::size_t index = 0; index < dependents.size(); ++index)
                    message += (index ? ", " : "") + dependents[index];
            }
            message += "\nRemove them too (--recursive) or override the check (--force).";
            throw std::runtime_error(message);
        }

        // Orphaned implicit dependencies.
        if (options.autoremove)
        {
            if (legacy_records)
            {
                plan.warnings.push_back(
                    "--autoremove skipped: dependency information is incomplete.");
            }
            else
            {
                for (bool grew = true; grew;)
                {
                    grew = false;
                    for (const auto &[candidate_id, candidate] : database.packages)
                    {
                        if (removal.count(candidate_id) || candidate.explicit_install ||
                            is_base_record(candidate))
                            continue;
                        const bool needed = std::any_of(
                            database.packages.begin(), database.packages.end(),
                            [&](const auto &entry)
                            {
                                return entry.first != candidate_id &&
                                       !removal.count(entry.first) &&
                                       record_needs(entry.second, candidate_id);
                            });
                        // Only treat it as an orphan when a removed package used it.
                        const bool used_by_removed = std::any_of(
                            removal.begin(), removal.end(),
                            [&](const std::string &removed)
                            {
                                return record_needs(database.packages.at(removed),
                                                    candidate_id);
                            });
                        if (!needed && used_by_removed)
                        {
                            removal.insert(candidate_id);
                            plan.orphans.push_back(candidate_id);
                            grew = true;
                        }
                    }
                }
            }
        }

        // Order: a package is removed only after every package in the set
        // that depends on it, so a failure never leaves a dependent without
        // its dependency.
        std::set<std::string> pending = removal;
        while (!pending.empty())
        {
            std::vector<std::string> ready;
            for (const std::string &node_id : pending)
            {
                const bool has_pending_dependent = std::any_of(
                    pending.begin(), pending.end(),
                    [&](const std::string &other)
                    {
                        return other != node_id &&
                               record_needs(database.packages.at(other), node_id);
                    });
                if (!has_pending_dependent)
                    ready.push_back(node_id);
            }
            if (ready.empty())
                ready.push_back(*pending.begin()); // dependency cycle: break it
            for (const std::string &node_id : ready)
            {
                plan.packages.push_back(node_id);
                pending.erase(node_id);
            }
        }

        for (const std::string &node_id : plan.packages)
        {
            if (!std::filesystem::exists(package_manifest_path(options.log_dir, node_id)))
                plan.missing_manifests.push_back(node_id);
        }
        if (!plan.missing_manifests.empty() && !options.force)
        {
            std::string message =
                "No file manifest was recorded for (was file tracking disabled?):";
            for (const std::string &node_id : plan.missing_manifests)
                message += " " + node_id;
            message += "\nPass --force to drop only their database records.";
            throw std::runtime_error(message);
        }
        return plan;
    }

    RemovalResult execute_package_removal(
        const RemovalPlan &plan,
        const RemovalOptions &options)
    {
        RemovalResult result;
        InstalledDatabase database = load_installed_database(options.rootfs_dir);
        const std::filesystem::path manifests_dir = options.log_dir / "manifests";

        for (const std::string &node_id : plan.packages)
        {
            const std::filesystem::path manifest_path =
                package_manifest_path(options.log_dir, node_id);
            const bool has_manifest = std::filesystem::exists(manifest_path);

            std::size_t removed_entries = 0;
            if (has_manifest)
            {
                const PackageManifest manifest = load_package_manifest(manifest_path);
                if (options.dry_run)
                {
                    std::cout << "[DRY-RUN REMOVE] " << node_id << " ("
                              << manifest.files.size() << " tracked entries)\n";
                    result.removed.push_back(node_id);
                    continue;
                }

                // Paths listed by any other manifest that is still present stay.
                std::set<std::string> protected_paths;
                if (std::filesystem::exists(manifests_dir))
                {
                    for (const auto &entry :
                         std::filesystem::directory_iterator(manifests_dir))
                    {
                        if (!entry.is_regular_file() ||
                            entry.path().extension() != ".json" ||
                            entry.path() == manifest_path)
                            continue;
                        const PackageManifest other = load_package_manifest(entry.path());
                        for (const TrackedFile &tracked : other.files)
                            protected_paths.insert(tracked.path);
                    }
                }
                removed_entries = uninstall_package_manifest(
                    manifest, options.rootfs_dir, protected_paths);
                std::error_code error;
                std::filesystem::remove(manifest_path, error);
                if (error)
                    throw std::runtime_error("Unable to delete manifest " +
                                             manifest_path.string() + ": " +
                                             error.message());
            }
            else if (options.dry_run)
            {
                std::cout << "[DRY-RUN REMOVE] " << node_id
                          << " (no manifest; database record only)\n";
                result.removed.push_back(node_id);
                continue;
            }

            database.packages.erase(node_id);
            save_installed_database(options.rootfs_dir, database);
            forget_checkpoint_entry(options.log_dir, node_id);
            result.entries_removed += removed_entries;
            result.removed.push_back(node_id);
            std::cout << "[REMOVE] " << node_id << " (" << removed_entries
                      << " entries removed)\n";
        }
        return result;
    }
} // namespace alfs::runner
