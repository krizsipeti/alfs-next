#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
    /// @brief Build-plan system settings type updated by explicit TOML overrides.
    struct SystemConfig;

    /// @brief Checks whether a profile name is supported by the planner.
    ///
    /// @param profile Profile identifier to validate.
    /// @return True when the profile is supported.
    inline constexpr bool is_supported_profile(std::string_view profile)
    {
        return profile == "lfs" || profile == "mlfs" || profile == "glfs" ||
               profile == "blfs-lfs" || profile == "blfs-mlfs" ||
               profile == "slfs-lfs" || profile == "slfs-mlfs";
    }

    /// @brief Checks whether a profile uses the MLFS base book.
    ///
    /// @param profile Profile identifier to inspect.
    /// @return True when the profile selects the MLFS base.
    inline constexpr bool profile_uses_mlfs_base(std::string_view profile)
    {
        return profile == "mlfs" || profile == "glfs" ||
               profile == "blfs-mlfs" || profile == "slfs-mlfs";
    }

    /// @brief Stores distribution, book, build, and system settings loaded from TOML.
    struct DistroConfig
    {
        std::string name = "custom-lfs";
        std::string profile = "lfs";
        std::string target_arch = "x86_64";
        std::string init_system = "systemd";
        int jobs = 8;
        /// @brief Optional persistent directory for verified downloaded source artifacts.
        std::string cache_dir;

        // Local directories
        std::string lfs_dir = "./books/lfs";
        std::string mlfs_dir = "./books/mlfs";
        std::string blfs_dir = "./books/blfs";
        std::string glfs_dir = "./books/glfs";
        std::string slfs_dir = "./books/slfs";

        // Remote Git repositories & optional branches/tags
        std::string lfs_repo = "https://git.linuxfromscratch.org/lfs.git";
        std::string mlfs_repo = "https://git.linuxfromscratch.org/lfs.git";
        std::string blfs_repo = "https://git.linuxfromscratch.org/blfs.git";
        std::string glfs_repo = "https://github.com/glfs-book/glfs";
        std::string slfs_repo = "https://github.com/glfs-book/slfs";

        std::string lfs_branch = "";
        std::string blfs_branch = "";
        std::string glfs_branch = "";
        std::string slfs_branch = "";

        bool include_recommended = true;
        bool include_optional = false;
        bool run_tests = false;

        std::string hostname = "lfs";
        std::string timezone = "UTC";
        std::string locale = "C.UTF-8";
        std::string keymap = "us";
        std::string paper_size = "A4";
        std::string kernel_config;
        /// @brief Whether hostname was explicitly present in the loaded TOML.
        bool hostname_configured = false;
        /// @brief Whether timezone was explicitly present in the loaded TOML.
        bool timezone_configured = false;
        /// @brief Whether locale was explicitly present in the loaded TOML.
        bool locale_configured = false;
        /// @brief Whether keymap was explicitly present in the loaded TOML.
        bool keymap_configured = false;
        bool kernel_config_configured = false;
        /// @brief Whether root_device was explicitly present in the loaded TOML.
        bool root_device_configured = false;
        /// @brief Whether root_fstype was explicitly present in the loaded TOML.
        bool root_fstype_configured = false;
        std::string root_device = "/dev/sda2";
        std::string root_fstype = "ext4";

        std::vector<std::string> selected_packages;

        /// @brief Loads distribution settings from a TOML file.
        ///
        /// @param path Path to the TOML configuration file.
        /// @return Parsed settings and explicit-field metadata.
        /// @throws std::runtime_error If the configuration cannot be parsed.
        static DistroConfig load_from_file(const std::string &path);

        /// @brief Saves the current settings as a TOML file.
        ///
        /// @param path Destination path for the configuration file.
        /// @throws std::runtime_error If the file cannot be opened for writing.
        void save_to_file(const std::string &path) const;

        /// @brief Applies explicitly configured system values to a build plan.
        ///
        /// @param system System settings stored in the loaded build plan.
        void apply_system_overrides(SystemConfig &system) const;
    };
} // namespace alfs::core
