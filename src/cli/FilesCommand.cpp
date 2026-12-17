#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "Commands.hpp"
#include "SpecOptions.hpp"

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

/// @brief Writes the counts of a manifest as a `summary` event.
/// @param manifest Manifest of the package.
/// @throws None.
void emit_files_summary(const runner::PackageManifest &manifest)
{
    std::size_t files = 0;
    std::size_t directories = 0;
    std::size_t symlinks = 0;
    std::uintmax_t bytes = 0;
    for (const runner::TrackedFile &tracked : manifest.files)
    {
        if (tracked.type == "dir")
        {
            ++directories;
        }
        else if (tracked.type == "symlink")
        {
            ++symlinks;
        }
        else
        {
            ++files;
            bytes += tracked.size;
        }
    }
    constexpr std::uintmax_t kBytesPerKiB = 1024;
    runner::EventStream::process().summary(
        "Files of " + manifest.node_id,
        {{"Files", std::to_string(files)},
         {"Directories", std::to_string(directories)},
         {"Symbolic links", std::to_string(symlinks)},
         {"Total size", bytes < kBytesPerKiB ? std::to_string(bytes) + " bytes"
                                             : runner::format_memory_kb(static_cast<std::int64_t>(
                                                   bytes / kBytesPerKiB))}},
        {});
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
    emit_files_summary(*manifest);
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
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::files_command_spec(), values);
    return {.subcommand = command,
            .run = [values]
            {
                return run_files({.node_id = values->text("node_id"),
                                  .rootfs = core::normal_path(values->text("rootfs")),
                                  .log_dir = values->text("logs"),
                                  .json = values->flag("json")});
            }};
}

} // namespace alfs::cli
