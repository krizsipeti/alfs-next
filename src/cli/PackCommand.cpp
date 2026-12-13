#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `pack`.
struct PackOptions
{
    std::string plan_dir = "build-plan";
    std::filesystem::path rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
    std::string format = "tar.zst";
    std::string out_dir = "./packages";
};

/// @brief Exports one binary package per manifest, in plan execution order.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the format is invalid or an export fails.
int run_pack(const PackOptions &options)
{
    const runner::PackageFormat format = runner::parse_package_format(options.format);
    if (format == runner::PackageFormat::None)
    {
        throw std::runtime_error("pack --format must be tar.zst, deb, or pacman");
    }
    const auto plan = core::load_build_plan(options.plan_dir);
    runner::PackageExportOptions export_options;
    export_options.format = format;
    export_options.output_dir = options.out_dir;
    export_options.target_arch = plan.target_arch;
    export_options.distro_name = plan.distro_name;

    const auto manifests =
        runner::load_package_manifests(options.rootfs, std::filesystem::path(options.log_dir));
    for (const std::string &node_id : plan.execution_order)
    {
        const auto node = plan.nodes.find(node_id);
        const auto stored = manifests.find(node_id);
        if (node == plan.nodes.end() || stored == manifests.end())
        {
            continue;
        }
        const runner::PackageManifest &manifest = stored->second.second;
        if (manifest.files.empty())
        {
            continue;
        }
        const auto out_path =
            runner::export_binary_package(node->second, manifest, options.rootfs, export_options);
        std::cout << "[PKG]   Exported " << out_path.filename().string() << '\n';
    }
    return 0;
}
} // namespace

Command register_pack_command(CLI::App &app)
{
    auto options = std::make_shared<PackOptions>();
    CLI::App *command =
        app.add_subcommand("pack", "Export binary packages from saved package manifests");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("--rootfs", options->rootfs, "Target LFS rootfs directory");
    command->add_option("--logs", options->log_dir, "Build logs directory with legacy manifests/");
    command
        ->add_option("-f,--format", options->format, "Binary package format (tar.zst, deb, pacman)")
        ->required();
    command->add_option("-o,--out", options->out_dir, "Output directory for binary packages");
    return {command, [options] { return run_pack(*options); }};
}

} // namespace alfs::cli
