#include "alfs/runner/PackageRegistration.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageUpgrades.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace alfs::runner
{

namespace
{
/// @brief Derives the package's documentation name from its primary source archive.
///
/// @param node Package node.
/// @return `foo` for `foo-1.2.3.tar.xz`, or an empty string without a versioned archive.
/// @throws None.
std::string documentation_name(const core::PackageNode &node)
{
    const auto archive = std::ranges::find_if(
        node.artifacts, [](const core::SourceArtifact &artifact) { return !artifact.is_patch; });
    if (archive == node.artifacts.end())
    {
        return {};
    }
    const std::string filename = std::filesystem::path(archive->filename).filename().string();
    for (std::size_t dash = filename.find('-'); dash != std::string::npos;
         dash = filename.find('-', dash + 1))
    {
        if (dash + 1 < filename.size() &&
            std::isdigit(static_cast<unsigned char>(filename[dash + 1])) != 0)
        {
            return filename.substr(0, dash);
        }
    }
    return {};
}

/// @brief Formats the current wall-clock time as an ISO-8601 UTC timestamp.
///
/// @return Timestamp in `YYYY-MM-DDTHH:MM:SSZ` form.
/// @throws std::runtime_error If UTC time conversion fails.
std::string current_utc_timestamp()
{
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc_time{};
    if (gmtime_r(&now, &utc_time) == nullptr)
    {
        throw std::runtime_error("Unable to format the package registration timestamp.");
    }
    std::ostringstream timestamp;
    timestamp << std::put_time(&utc_time, "%Y-%m-%dT%H:%M:%SZ");
    return timestamp.str();
}

/// @brief Tells whether a user-named package ID selects a plan node.
///
/// @param explicit_ids Package IDs the user named.
/// @param node_id Plan node identifier.
/// @return True for the node itself or one of its group members.
/// @throws None.
bool is_explicit(const std::vector<std::string> &explicit_ids, const std::string &node_id)
{
    return std::ranges::any_of(explicit_ids,
                               [&](const std::string &requested)
                               {
                                   return requested == node_id ||
                                          requested.starts_with(node_id +
                                                                core::kGroupMemberSeparator);
                               });
}
} // namespace

std::optional<DocumentedVersion> find_documented_version(const std::filesystem::path &rootfs,
                                                         const core::PackageNode &node)
{
    const std::string name = documentation_name(node);
    const std::filesystem::path doc_root = rootfs / "usr" / "share" / "doc";
    std::error_code error;
    if (name.empty() || !std::filesystem::is_directory(doc_root, error))
    {
        return std::nullopt;
    }
    std::optional<DocumentedVersion> newest;
    const std::string prefix = name + "-";
    for (const auto &entry : std::filesystem::directory_iterator(doc_root, error))
    {
        const std::string directory = entry.path().filename().string();
        if (!directory.starts_with(prefix) || directory.size() == prefix.size() ||
            std::isdigit(static_cast<unsigned char>(directory[prefix.size()])) == 0)
        {
            continue;
        }
        std::string version = directory.substr(prefix.size());
        if (!newest || compare_package_versions(version, newest->version) > 0)
        {
            newest = DocumentedVersion{.version = std::move(version), .directory = entry.path()};
        }
    }
    return newest;
}

std::vector<RegistrationEntry>
plan_package_registration(const std::filesystem::path &rootfs, const core::BuildPlan &plan,
                          const std::vector<std::string> &node_ids,
                          const std::vector<std::string> &explicit_ids)
{
    std::vector<RegistrationEntry> entries;
    entries.reserve(node_ids.size());
    for (const std::string &node_id : node_ids)
    {
        const core::PackageNode &node = plan.nodes.at(node_id);
        const bool base_package =
            node.book == core::BookSource::LFS || node.book == core::BookSource::MLFS;
        RegistrationEntry entry{.node_id = node_id,
                                .name = node.name,
                                .version = infer_node_version(node),
                                .evidence = {},
                                .explicit_install =
                                    !base_package && is_explicit(explicit_ids, node_id)};
        if (const auto documented = find_documented_version(rootfs, node))
        {
            entry.version = documented->version;
            entry.evidence = documented->directory;
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

void register_packages(const std::filesystem::path &rootfs, const core::BuildPlan &plan,
                       const std::vector<RegistrationEntry> &entries)
{
    InstalledDatabase database = load_installed_database(rootfs);
    const std::string now = current_utc_timestamp();
    for (const RegistrationEntry &entry : entries)
    {
        const core::PackageNode &node = plan.nodes.at(entry.node_id);
        const auto existing = database.packages.find(entry.node_id);
        const bool known = existing != database.packages.end();
        InstalledPackageRecord record;
        record.node_id = entry.node_id;
        record.name = node.name;
        record.version = entry.version;
        record.book = nlohmann::json(node.book).get<std::string>();
        record.node_hash = node.compute_node_hash();
        record.installed_at =
            known && !existing->second.installed_at.empty() ? existing->second.installed_at : now;
        record.explicit_install =
            entry.explicit_install || (known && existing->second.explicit_install);
        record.dependencies = node.resolved_dependencies;
        record.runtime_dependencies = node.resolved_runtime_dependencies;
        record.dependencies_recorded = true;
        record.subpackages = node.selected_subpackages;
        database.packages.insert_or_assign(entry.node_id, std::move(record));
    }
    database.distro_name = plan.distro_name;
    database.profile = plan.profile;
    database.target_arch = plan.target_arch;
    database.init_system = plan.init_system;
    save_installed_database(rootfs, database);
}

} // namespace alfs::runner
