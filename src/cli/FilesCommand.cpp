#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `files`.
struct FilesOptions
{
    std::string node_id;
    std::filesystem::path rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
    bool json = false;
};

/// @brief Prints a manifest in `ls -l`-like form: type, mode, owner, size, path.
/// @param manifest Manifest to print.
/// @throws None.
void print_manifest(const runner::PackageManifest &manifest)
{
    std::cout << "Package: " << manifest.node_id << " (" << manifest.files.size() << " entries)\n";
    for (const auto &tracked : manifest.files)
    {
        const char type_char = tracked.type == "dir" ? 'd' : tracked.type == "symlink" ? 'l' : 'f';
        std::cout << type_char << ' ' << std::oct << std::setw(4) << std::setfill('0')
                  << tracked.mode << std::dec << ' ' << tracked.uid << ':' << tracked.gid << ' '
                  << std::setw(10) << std::setfill(' ') << tracked.size << ' ' << tracked.path;
        if (tracked.type == "symlink")
        {
            std::cout << " -> " << tracked.symlink_target;
        }
        std::cout << '\n';
    }
}

/// @brief Lists the files recorded in one package's manifest.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If no manifest exists for the package.
int run_files(const FilesOptions &options)
{
    std::optional<runner::PackageManifest> manifest;
    {
        auto manifests =
            runner::load_package_manifests(options.rootfs, std::filesystem::path(options.log_dir));
        if (const auto found = manifests.find(options.node_id); found != manifests.end())
        {
            manifest = std::move(found->second.second);
        }
    }
    if (!manifest)
    {
        throw std::runtime_error("No manifest found for package: " + options.node_id);
    }
    if (options.json)
    {
        const nlohmann::json json_doc = *manifest;
        std::cout << json_doc.dump(2) << '\n';
    }
    else
    {
        print_manifest(*manifest);
    }
    return 0;
}
} // namespace

Command register_files_command(CLI::App &app)
{
    auto options = std::make_shared<FilesOptions>();
    CLI::App *command = app.add_subcommand("files", "List installed files recorded for a package");
    command->add_option("node_id", options->node_id, "Package node identifier")->required();
    command->add_option("--rootfs", options->rootfs,
                        "Target root filesystem (manifests in var/lib/alfs/manifests)");
    command->add_option("--logs", options->log_dir, "Build logs directory with legacy manifests/");
    command->add_flag("--json", options->json, "Print manifest as JSON");
    return {command, [options] { return run_files(*options); }};
}

} // namespace alfs::cli
