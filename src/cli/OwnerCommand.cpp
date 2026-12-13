#include "alfs/runner/PackageManifest.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `owner`.
struct OwnerOptions
{
    std::string path;
    std::filesystem::path rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
};

/// @brief Normalizes a path to the absolute, trailing-slash-free form manifests use.
/// @param path In-chroot path as typed by the user.
/// @return Normalized path.
/// @throws None.
std::string normalize_manifest_path(std::string path)
{
    if (path.empty() || path.front() != '/')
    {
        path = "/" + path;
    }
    while (path.size() > 1 && path.back() == '/')
    {
        path.pop_back();
    }
    return path;
}

/// @brief Prints every package manifest that records a path.
/// @param options Parsed options.
/// @return 0 when at least one manifest owns the path, otherwise 1.
/// @throws std::runtime_error If a manifest cannot be read.
int run_owner(const OwnerOptions &options)
{
    const std::string normalized = normalize_manifest_path(options.path);
    bool any_owner = false;
    for (const auto &[node_id, entry] :
         runner::load_package_manifests(options.rootfs, std::filesystem::path(options.log_dir)))
    {
        for (const auto &tracked : entry.second.files)
        {
            if (tracked.path == normalized)
            {
                std::cout << node_id << ": " << tracked.path << " (" << tracked.type << ")\n";
                any_owner = true;
            }
        }
    }
    if (!any_owner)
    {
        std::cout << "No package manifest owns: " << normalized << '\n';
        return 1;
    }
    return 0;
}
} // namespace

Command register_owner_command(CLI::App &app)
{
    auto options = std::make_shared<OwnerOptions>();
    CLI::App *command =
        app.add_subcommand("owner", "Find which package manifest owns a rootfs path");
    command->add_option("path", options->path, "In-chroot file or directory path")->required();
    command->add_option("--rootfs", options->rootfs,
                        "Target root filesystem (manifests in var/lib/alfs/manifests)");
    command->add_option("--logs", options->log_dir, "Build logs directory with legacy manifests/");
    return {command, [options] { return run_owner(*options); }};
}

} // namespace alfs::cli
