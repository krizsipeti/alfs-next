#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildProgress.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Bytes in a KiB.
constexpr std::uintmax_t kBytesPerKiB = 1024;

/// @brief Lists the plan nodes that have a manifest with files, in plan execution order.
/// @param plan Build plan.
/// @param manifests Manifests saved by `build`.
/// @return Node IDs to export.
/// @throws None.
std::vector<std::string> packable_nodes(
    const core::BuildPlan &plan,
    const std::map<std::string, std::pair<std::filesystem::path, runner::PackageManifest>>
        &manifests)
{
    std::vector<std::string> nodes;
    for (const std::string &node_id : plan.execution_order)
    {
        const auto stored = manifests.find(node_id);
        if (plan.nodes.contains(node_id) && stored != manifests.end() &&
            !stored->second.second.files.empty())
        {
            nodes.push_back(node_id);
        }
    }
    return nodes;
}

/// @brief Exports one binary package per manifest, in plan execution order.
///
/// @details Writes a `progress` event per package and the totals as a `summary` event.
/// @param values Values of the options described by `core::pack_command_spec()`.
/// @return Exit code 0.
/// @throws std::runtime_error If the format is invalid or an export fails.
int run_pack(const core::OptionValues &values)
{
    const runner::PackageFormat format = runner::parse_package_format(values.text("format"));
    if (format == runner::PackageFormat::None)
    {
        throw std::runtime_error("pack --format must be tar.zst, deb, or pacman");
    }
    const auto plan = core::load_build_plan(values.text("plan"));
    const std::filesystem::path rootfs = core::normal_path(values.text("rootfs"));
    const runner::TargetLock target_lock(rootfs, runner::TargetLockMode::Shared);
    runner::PackageExportOptions export_options;
    export_options.format = format;
    export_options.output_dir = values.text("out");
    export_options.target_arch = plan.target_arch;
    export_options.distro_name = plan.distro_name;

    const auto manifests =
        runner::load_package_manifests(rootfs, std::filesystem::path(values.text("logs")));
    const std::vector<std::string> nodes = packable_nodes(plan, manifests);
    runner::ProgressSnapshot progress;
    progress.total = nodes.size();
    std::uintmax_t total_bytes = 0;
    for (const std::string &node_id : nodes)
    {
        progress.node_id = node_id;
        progress.step = "pack";
        runner::EventStream::process().progress(progress);
        const auto out_path = runner::export_binary_package(
            plan.nodes.at(node_id), manifests.at(node_id).second, rootfs, export_options);
        std::error_code error;
        total_bytes += std::filesystem::file_size(out_path, error);
        std::cout << "[PKG]   Exported " << out_path.filename().string() << '\n';
        ++progress.done;
    }
    progress.node_id.clear();
    progress.step.clear();
    runner::EventStream::process().progress(progress);
    runner::EventStream::process().summary(
        "Exported binary packages",
        {{"Packages", std::to_string(nodes.size())},
         {"Format", values.text("format")},
         {"Directory", export_options.output_dir.string()},
         {"Total size",
          runner::format_memory_kb(static_cast<std::int64_t>(total_bytes / kBytesPerKiB))}},
        nodes.empty() ? std::vector<std::string>{"No package has a saved manifest with files; "
                                                 "build with file tracking first."}
                      : std::vector<std::string>{});
    return 0;
}
} // namespace

Command register_pack_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::pack_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_pack(*values); }};
}

} // namespace alfs::cli
