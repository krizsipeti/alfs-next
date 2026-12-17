#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Commands.hpp"
#include "SpecOptions.hpp"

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
    std::vector<std::pair<std::string, std::string>> owners;
    for (const auto &[node_id, entry] :
         runner::load_package_manifests(options.rootfs, std::filesystem::path(options.log_dir)))
    {
        for (const auto &tracked : entry.second.files)
        {
            if (tracked.path == normalized)
            {
                std::cout << node_id << ": " << tracked.path << " (" << tracked.type << ")\n";
                owners.emplace_back(node_id, tracked.type);
            }
        }
    }
    runner::EventStream::process().summary(
        owners.empty() ? "No package owns " + normalized : "Owners of " + normalized, owners, {});
    if (owners.empty())
    {
        std::cout << "No package manifest owns: " << normalized << '\n';
        return 1;
    }
    return 0;
}
} // namespace

Command register_owner_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::owner_command_spec(), values);
    return {.subcommand = command,
            .run = [values]
            {
                return run_owner({.path = values->text("path"),
                                  .rootfs = core::normal_path(values->text("rootfs")),
                                  .log_dir = values->text("logs")});
            }};
}

} // namespace alfs::cli
