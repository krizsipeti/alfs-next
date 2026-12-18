#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/DependencySet.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Stores the build inputs and dependencies for a package node in a build plan.
struct PackageNode
{
    std::string node_id;
    std::string xml_id;
    /// @brief Basename of the rendered HTML page (from `<?dbhtml filename?>`)
    ///        when it differs from `xml_id`; external `ulink` references use it.
    std::string html_name;
    std::string name;
    std::vector<std::string> menu_path;
    std::string version;
    BookSource book = BookSource::BLFS;
    int pass = 1;
    bool buildable = true;
    bool auto_schedule = true;

    ExecContext context = ExecContext::ChrootRoot;
    std::vector<SourceArtifact> artifacts;
    DependencySet dependencies;
    // Parse-time references to separate dependency-list sections.
    std::vector<std::string> dependency_sections;
    std::map<std::string, std::string> env_overrides;
    std::vector<std::string> resolved_dependencies;
    /// @brief Scheduled post-install (runtime) dependencies; informational
    ///        only, they are not part of the build hash or the build order.
    std::vector<std::string> resolved_runtime_dependencies;
    /// @brief For grouped packages built only partially: the selected
    ///        member names (see group_members()); empty means every member.
    std::vector<std::string> selected_subpackages;
    std::vector<BuildStep> steps;
    std::string env_preamble;
    /// @brief Book placeholders (such as `<username>`) whose commands were
    ///        left out because only the user can supply the value.
    std::vector<std::string> manual_placeholders;
    /// @brief Every book placeholder (as written, such as `<LOGIN>`) the
    ///        node's commands ask the user for, filled or not; the
    ///        configurator lists them. Parse-time only: not part of the
    ///        plan's JSON or the node hash (the filled commands are).
    std::vector<std::string> user_placeholders;

    /// @brief Estimated installed disk space in megabytes.
    double estimated_disk_mb = 0.0;
    double estimated_sbu = 0.0;
    bool create_snapshot_after = false;
    /// @brief The book says building needs an Internet connection
    ///        (`&build-use-internet;`): the sandbox keeps the network for its steps.
    bool needs_network = false;
    /// @brief Kernel options the page's "Kernel Configuration" section asks for.
    ///        Serialized in the plan but not part of the node hash: the
    ///        package itself builds the same either way.
    std::vector<KernelOption> kernel_options;
    /// @brief Parse-time only: IDs of other pages' kernel sections the page's
    ///        kernel section points to (such as `wireless-kernel`); the loader
    ///        copies their options into @ref kernel_options.
    std::vector<std::string> kernel_option_refs;
    /// @brief Kernel node only: the `SYMBOL action` settings of the planned
    ///        packages (core::kernel_option_settings()) applied after the
    ///        kernel is configured. Part of the node hash when not empty.
    std::vector<std::string> kernel_settings;

    /// @brief Computes a deterministic SHA-256 hash from a package's build inputs.
    ///
    /// @param inherited_env_preamble Host environment preamble inherited from the plan.
    /// @return Lowercase hexadecimal SHA-256 hash of the package ID and build inputs.
    /// @throws std::runtime_error If OpenSSL cannot calculate the digest.
    [[nodiscard]] std::string compute_node_hash(std::string_view inherited_env_preamble = {}) const;

    /// @brief Computes a resume-unit hash from the package's common build inputs.
    ///
    /// @param step Build step associated with the resume unit.
    /// @param inherited_env_preamble Host environment preamble inherited from the plan.
    /// @return Deterministic lowercase hexadecimal SHA-256 hash of the build step.
    /// @throws std::runtime_error If OpenSSL cannot calculate the digest.
    [[nodiscard]] std::string compute_step_hash(const BuildStep &step,
                                                std::string_view inherited_env_preamble = {}) const;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
        PackageNode, node_id, xml_id, html_name, name, menu_path, version, book, pass, buildable,
        auto_schedule, context, artifacts, dependencies, dependency_sections, env_overrides,
        resolved_dependencies, resolved_runtime_dependencies, selected_subpackages, steps,
        env_preamble, manual_placeholders, estimated_disk_mb, estimated_sbu, create_snapshot_after,
        needs_network, kernel_options, kernel_settings)
};

/// @brief One member of a grouped package page (Xorg Libraries, XCB
///        Utilities, ...), derived from its `package:<file>` resume units.
struct GroupMember
{
    /// @brief File name used in the resume unit (may contain a URL path).
    std::string unit_file;
    /// @brief Archive stem shown to the user, e.g. `libX11-1.8.14`.
    std::string label;
    /// @brief Version-less member name used in selections, e.g. `libX11`.
    std::string name;
    /// @brief Index of the matching source artifact, or -1 when unknown.
    int artifact_index = -1;
};

/// @brief Lists the members of a grouped package in build order.
///
/// @param node Package node to inspect.
/// @return Members in the order of their first-phase `package:` units;
///         empty for ordinary packages.
/// @throws None.
[[nodiscard]] std::vector<GroupMember> group_members(const PackageNode &node);

/// @brief Separator between a grouped package ID and a member name in a
///        selection, e.g. `blfs:xorg7-lib/libX11`.
inline constexpr char kGroupMemberSeparator = '/';

} // namespace alfs::core
