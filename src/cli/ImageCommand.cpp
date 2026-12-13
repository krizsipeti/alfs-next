#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/ImageBuilder.hpp"
#include "alfs/runner/TargetSystem.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `image`.
struct ImageCommandOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string plan_dir = "build-plan";
    std::string rootfs = "/mnt/lfs";
    std::string log_dir = "./logs";
    std::string output;
    std::string format;
    std::string boot;
    std::string size;
    std::string cmdline;
    std::uint64_t esp_size_mb = 0;
    bool no_initramfs = false;
    bool dry_run = false;
    CLI::Option *output_option = nullptr;
    CLI::Option *format_option = nullptr;
    CLI::Option *boot_option = nullptr;
};

/// @brief Merges command-line image options with the configured defaults.
///
/// @param options Parsed options; command-line values take precedence.
/// @param config Distribution configuration.
/// @param plan Plan the rootfs was built from.
/// @return Options for the image builder.
/// @throws std::runtime_error If a format or boot mode is invalid.
runner::ImageBuildOptions make_image_options(const ImageCommandOptions &options,
                                             const core::DistroConfig &config,
                                             const core::BuildPlan &plan)
{
    runner::ImageBuildOptions image;
    image.rootfs_dir = options.rootfs;
    image.sources_dir = std::filesystem::path(options.rootfs) / "sources";
    image.log_dir = options.log_dir;
    image.output_file = options.output_option->count() > 0
                            ? std::filesystem::path(options.output)
                            : std::filesystem::path(config.image_output);
    image.format = runner::parse_image_format(
        options.format_option->count() > 0 ? options.format : config.image_format);
    image.format_explicit = options.format_option->count() > 0;
    image.boot_mode = runner::parse_boot_mode(
        options.boot_option->count() > 0 ? options.boot : config.image_boot_mode);
    image.generate_initramfs = config.image_generate_initramfs && !options.no_initramfs;
    image.disk_size = options.size.empty() ? config.image_size : options.size;
    image.esp_size_mb = options.esp_size_mb == 0 ? config.image_esp_size_mb : options.esp_size_mb;
    image.kernel_cmdline = options.cmdline.empty() ? config.image_kernel_cmdline : options.cmdline;
    image.target_arch = plan.target_arch.empty() ? config.target_arch : plan.target_arch;
    image.root_fstype = config.root_fstype;
    image.dry_run = options.dry_run;
    return image;
}

/// @brief Creates a bootable disk image from a built root filesystem.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If the rootfs, plan, or image tools are unusable.
int run_image(const ImageCommandOptions &options)
{
    const core::DistroConfig config = load_config_if_present(options.config_path);
    const auto plan = core::load_build_plan(options.plan_dir);
    (void)runner::resolve_target_mode(options.rootfs, false);
    runner::ImageBuilder{}.build(plan, make_image_options(options, config, plan));
    return 0;
}
} // namespace

Command register_image_command(CLI::App &app)
{
    auto options = std::make_shared<ImageCommandOptions>();
    CLI::App *command =
        app.add_subcommand("image", "Create a rootless bootable disk image from a built rootfs");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("-c,--config", options->config_path, "Optional distro configuration");
    command->add_option("--rootfs", options->rootfs, "Built target root filesystem");
    command->add_option("--logs", options->log_dir, "Build logs and ownership-map directory");
    options->output_option =
        command->add_option("-o,--output", options->output, "Output disk image file");
    options->format_option =
        command->add_option("-f,--format", options->format, "Image format: raw or qcow2")
            ->check(CLI::IsMember(std::vector<std::string>{"raw", "qcow2"}));
    options->boot_option =
        command->add_option("--boot", options->boot, "Boot mode: hybrid, uefi, or bios")
            ->check(CLI::IsMember(std::vector<std::string>{"hybrid", "uefi", "bios"}));
    command->add_flag("--no-initramfs", options->no_initramfs,
                      "Do not generate an initramfs when none exists");
    command->add_option("--size", options->size, "Disk size, for example auto, 4G, or 8192M");
    command->add_option("--esp-size", options->esp_size_mb, "EFI System Partition size in MiB")
        ->check(CLI::PositiveNumber);
    command->add_option("--cmdline", options->cmdline,
                        "Kernel command line for the generated image");
    command->add_flag("--dry-run", options->dry_run,
                      "Print the planned image layout without writing files");
    return {command, [options] { return run_image(*options); }};
}

} // namespace alfs::cli
