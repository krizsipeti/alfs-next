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

    struct DependencySet
    {
        std::vector<std::string> required;
        std::vector<std::string> recommended;
        std::vector<std::string> optional;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE(DependencySet, required, recommended, optional)
    };

    /// @brief A build-plan egy csomópontjának fordítható adatait és függőségeit tárolja.
    struct PackageNode
    {
        std::string node_id;
        std::string xml_id;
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
        std::vector<BuildStep> steps;
        std::string env_preamble;

        double estimated_sbu = 0.0;
        bool create_snapshot_after = false;

        /// @brief Determinisztikus SHA-256 lenyomatot számít a csomag build-bemeneteiből.
        ///
        /// @param inherited_env_preamble A tervből örökölt host környezeti előkészítés.
        /// @return A csomagazonosítóhoz és build-bemenetekhez tartozó hexadecimális SHA-256.
        /// @throws std::runtime_error Ha az OpenSSL nem tudja kiszámítani a lenyomatot.
        [[nodiscard]] std::string compute_node_hash(
            std::string_view inherited_env_preamble = {}) const;

        /// @brief Lenyomatot számít egy resume-egységhez a csomag közös bemeneteivel.
        ///
        /// @param step Az egységhez tartozó build-lépés.
        /// @param inherited_env_preamble A tervből örökölt host környezeti előkészítés.
        /// @return A build-lépés determinisztikus hexadecimális SHA-256 lenyomata.
        /// @throws std::runtime_error Ha az OpenSSL nem tudja kiszámítani a lenyomatot.
        [[nodiscard]] std::string compute_step_hash(
            const BuildStep &step,
            std::string_view inherited_env_preamble = {}) const;

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            PackageNode,
            node_id, xml_id, name, menu_path, version, book, pass, buildable, auto_schedule,
            context, artifacts, dependencies, dependency_sections, env_overrides,
            resolved_dependencies, steps, env_preamble, estimated_sbu, create_snapshot_after)
    };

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

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            SystemConfig, hostname, timezone, locale, keymap, paper_size,
            kernel_config, root_device, root_fstype)
    };

    /// @brief A végrehajtási sorrendet, globális build-konfigurációt és csomópontokat tartalmazza.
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

        NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
            BuildPlan, schema_version, distro_name, profile, target_arch,
            init_system,
            host_requirements_book, host_requirements_script,
            bootstrap_layout_commands, host_cross_env_script,
            chroot_setup_commands, system, book_revisions,
            execution_order, nodes, warnings)
    };

} // namespace alfs::core
