#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/ImageBuilder.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Merges command-line image options with the configured defaults.
///
/// @param values Values of the options described by `core::image_command_spec()`; command-line
///        values take precedence.
/// @param config Distribution configuration.
/// @param plan Plan the rootfs was built from.
/// @return Options for the image builder.
/// @throws std::runtime_error If a format, boot mode, or ESP size is invalid.
runner::ImageBuildOptions make_image_options(const core::OptionValues &values,
                                             const core::DistroConfig &config,
                                             const core::BuildPlan &plan)
{
    const auto text_or = [&values](const std::string &name, const std::string &fallback)
    {
        return values.given(name) ? values.text(name) : fallback;
    };
    runner::ImageBuildOptions image;
    image.rootfs_dir = core::normal_path(values.text("rootfs"));
    image.sources_dir = image.rootfs_dir / "sources";
    image.log_dir = values.text("logs");
    image.output_file = text_or("output", config.image_output);
    image.format = runner::parse_image_format(text_or("format", config.image_format));
    image.format_explicit = values.given("format");
    image.boot_mode = runner::parse_boot_mode(text_or("boot", config.image_boot_mode));
    image.generate_initramfs = config.image_generate_initramfs && !values.flag("no-initramfs");
    image.disk_size = text_or("size", config.image_size);
    image.esp_size_mb = config.image_esp_size_mb;
    if (values.given("esp-size"))
    {
        const int esp_size = values.integer("esp-size", 0);
        if (esp_size <= 0)
        {
            throw std::runtime_error("--esp-size must be a positive number of MiB");
        }
        image.esp_size_mb = static_cast<std::uint64_t>(esp_size);
    }
    image.kernel_cmdline = text_or("cmdline", config.image_kernel_cmdline);
    image.target_arch = plan.target_arch.empty() ? config.target_arch : plan.target_arch;
    if (core::is_x86_32_arch(image.target_arch) && image.boot_mode == runner::BootMode::Hybrid)
    {
        // The x86_64 EFI loader cannot start a 32-bit kernel; --boot uefi is refused.
        std::cout << "[NOTE]  A 32-bit x86 system (target_arch " << image.target_arch
                  << ") boots through the BIOS only: building a BIOS image without an EFI "
                     "system partition.\n";
        image.boot_mode = runner::BootMode::Bios;
    }
    // The plan carries the system settings; [system].root_fstype overrides them
    // only when the file sets it, as for build.
    image.root_fstype =
        config.root_fstype_configured ? config.root_fstype : plan.system.root_fstype;
    image.dry_run = values.flag("dry-run");
    return image;
}

/// @brief Writes the result of `image` as a `summary` event.
/// @param image Options the image was built with.
/// @throws None.
void emit_image_summary(const runner::ImageBuildOptions &image)
{
    std::string boot_mode = "hybrid";
    if (image.boot_mode == runner::BootMode::Uefi)
    {
        boot_mode = "uefi";
    }
    else if (image.boot_mode == runner::BootMode::Bios)
    {
        boot_mode = "bios";
    }
    std::vector<std::pair<std::string, std::string>> items = {
        {"Output", image.output_file.string()},
        {"Boot mode", boot_mode},
        {"Disk size", image.disk_size},
        {"Kernel command line", image.kernel_cmdline}};
    std::error_code error;
    const std::uintmax_t bytes = std::filesystem::file_size(image.output_file, error);
    if (!image.dry_run && !error)
    {
        constexpr std::uintmax_t kBytesPerKiB = 1024;
        items.emplace_back(
            "File size", runner::format_memory_kb(static_cast<std::int64_t>(bytes / kBytesPerKiB)));
    }
    runner::EventStream::process().summary(
        image.dry_run ? "Planned disk image (dry run)" : "Created disk image", items, {});
}

/// @brief Creates a bootable disk image from a built root filesystem.
/// @param values Parsed option values.
/// @return Exit code 0.
/// @throws std::runtime_error If the rootfs, plan, or image tools are unusable.
int run_image(const core::OptionValues &values)
{
    const core::DistroConfig config = load_config_option(values);
    const auto plan = core::load_build_plan(values.text("plan"));
    (void)runner::resolve_target_mode(values.text("rootfs"), false);
    const runner::TargetLock target_lock(values.text("rootfs"), runner::TargetLockMode::Shared);
    const runner::ImageBuildOptions image = make_image_options(values, config, plan);
    runner::ImageBuilder::build(plan, image);
    emit_image_summary(image);
    return 0;
}
} // namespace

Command register_image_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::image_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_image(*values); }};
}

} // namespace alfs::cli
