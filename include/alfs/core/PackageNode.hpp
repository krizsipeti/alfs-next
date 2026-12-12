#pragma once
#include <string>
#include <vector>
#include <map>
#include <string_view>
#include <nlohmann/json.hpp>

namespace alfs::core
{

    enum class BookSource
    {
        LFS,
        MLFS,
        BLFS,
        GLFS,
        SLFS,
        Custom
    };
    enum class ExecContext
    {
        HostCrossUser,
        ChrootRoot,
        ChrootUnprivileged
    };
    enum class CommandRole
    {
        Configure,
        Build,
        Test,
        Install,
        PostInstall
    };

    NLOHMANN_JSON_SERIALIZE_ENUM(BookSource, {{BookSource::LFS, "lfs"},
                                              {BookSource::MLFS, "mlfs"},
                                              {BookSource::BLFS, "blfs"},
                                              {BookSource::GLFS, "glfs"},
                                              {BookSource::SLFS, "slfs"},
                                              {BookSource::Custom, "custom"}})

    NLOHMANN_JSON_SERIALIZE_ENUM(ExecContext, {{ExecContext::HostCrossUser, "host_cross_user"},
                                               {ExecContext::ChrootRoot, "chroot_root"},
                                               {ExecContext::ChrootUnprivileged, "chroot_unprivileged"}})

    NLOHMANN_JSON_SERIALIZE_ENUM(CommandRole, {{CommandRole::Configure, "configure"},
                                               {CommandRole::Build, "build"},
                                               {CommandRole::Test, "test"},
                                               {CommandRole::Install, "install"},
                                               {CommandRole::PostInstall, "post_install"}})

    struct SourceArtifact
    {
        std::string url;
        std::string filename;
        std::string hash_algo;
        std::string checksum;
        bool is_patch = false;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE(SourceArtifact, url, filename, hash_algo, checksum, is_patch)
    };

    struct BuildStep
    {
        CommandRole role = CommandRole::Build;
        std::vector<std::string> commands;
        bool allow_failure = false;
        std::string resume_unit;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BuildStep, role, commands, allow_failure, resume_unit)
    };

    /// @brief Dependency references of one package, grouped by book classification.
    ///
    /// @details The `runtime_*` lists hold links marked `role="runtime"`
    /// (BLFS "Postinstall" dependencies). They are scheduled with the package
    /// but impose no build-order edge, because they only have to be present
    /// once the package is installed.
    struct DependencySet
    {
        std::vector<std::string> required;
        std::vector<std::string> recommended;
        std::vector<std::string> optional;
        /// @brief Required post-install (runtime) dependencies.
        std::vector<std::string> runtime_required;
        /// @brief Recommended post-install (runtime) dependencies.
        std::vector<std::string> runtime_recommended;
        /// @brief Optional post-install (runtime) dependencies.
        std::vector<std::string> runtime_optional;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            DependencySet, required, recommended, optional,
            runtime_required, runtime_recommended, runtime_optional)
    };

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

        /// @brief Estimated installed disk space in megabytes.
        double estimated_disk_mb = 0.0;
        double estimated_sbu = 0.0;
        bool create_snapshot_after = false;

        /// @brief Computes a deterministic SHA-256 hash from a package's build inputs.
        ///
        /// @param inherited_env_preamble Host environment preamble inherited from the plan.
        /// @return Lowercase hexadecimal SHA-256 hash of the package ID and build inputs.
        /// @throws std::runtime_error If OpenSSL cannot calculate the digest.
        [[nodiscard]] std::string compute_node_hash(
            std::string_view inherited_env_preamble = {}) const;

        /// @brief Computes a resume-unit hash from the package's common build inputs.
        ///
        /// @param step Build step associated with the resume unit.
        /// @param inherited_env_preamble Host environment preamble inherited from the plan.
        /// @return Deterministic lowercase hexadecimal SHA-256 hash of the build step.
        /// @throws std::runtime_error If OpenSSL cannot calculate the digest.
        [[nodiscard]] std::string compute_step_hash(
            const BuildStep &step,
            std::string_view inherited_env_preamble = {}) const;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            PackageNode,
            node_id, xml_id, html_name, name, menu_path, version, book, pass, buildable, auto_schedule,
            context, artifacts, dependencies, dependency_sections, env_overrides,
            resolved_dependencies, resolved_runtime_dependencies, selected_subpackages,
            steps, env_preamble, estimated_disk_mb, estimated_sbu,
            create_snapshot_after)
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

    /// @brief Stores target system configuration used by generated system files.
    struct SystemConfig
    {
        std::string hostname = "lfs";
        std::string timezone = "UTC";
        std::string locale = "C.UTF-8";
        std::string keymap = "us";
        std::string paper_size = "A4";
        std::string kernel_config;
        std::string root_device = "/dev/sda2";
        std::string root_fstype = "ext4";
        /// @brief Optional systemd network interface name.
        std::string network_device;
        /// @brief Optional static IP address and prefix.
        std::string ip_address;
        /// @brief Optional static network gateway.
        std::string gateway;
        /// @brief Optional DNS server.
        std::string dns_server;
        /// @brief Optional DNS domain name.
        std::string domain_name;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            SystemConfig, hostname, timezone, locale, keymap, paper_size,
            kernel_config, root_device, root_fstype, network_device,
            ip_address, gateway, dns_server, domain_name)
    };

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

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            BuildPlan, schema_version, distro_name, profile, target_arch,
            init_system,
            host_requirements_book, host_requirements_script,
            bootstrap_layout_commands, host_cross_env_script,
            chroot_setup_commands, system, book_revisions,
            execution_order, nodes, warnings)
    };

} // namespace alfs::core
