#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
    inline constexpr bool is_supported_profile(std::string_view profile)
    {
        return profile == "lfs" || profile == "mlfs" || profile == "glfs" ||
               profile == "blfs-lfs" || profile == "blfs-mlfs" ||
               profile == "slfs-lfs" || profile == "slfs-mlfs";
    }

    inline constexpr bool profile_uses_mlfs_base(std::string_view profile)
    {
        return profile == "mlfs" || profile == "glfs" ||
               profile == "blfs-mlfs" || profile == "slfs-mlfs";
    }

    struct DistroConfig
    {
        std::string name = "custom-lfs";
        std::string profile = "lfs";
        std::string target_arch = "x86_64";
        std::string init_system = "systemd";
        int jobs = 8;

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
        bool kernel_config_configured = false;
        std::string root_device = "/dev/sda2";
        std::string root_fstype = "ext4";

        std::vector<std::string> selected_packages;

        static DistroConfig load_from_file(const std::string &path);
        void save_to_file(const std::string &path) const;
    };
} // namespace alfs::core
