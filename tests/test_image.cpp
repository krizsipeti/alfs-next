#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/ImageBuilder.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
/// @brief Returns whether a host executable is available through PATH.
/// @param name Executable basename to locate.
/// @return True when an executable file can be found.
/// @throws None.
bool has_tool(const std::string &name)
{
    const char *path = std::getenv("PATH");
    if (path == nullptr)
        return false;
    std::stringstream paths(path);
    std::string directory;
    while (std::getline(paths, directory, ':'))
        if (::access((std::filesystem::path(directory) / name).c_str(), X_OK) == 0)
            return true;
    return false;
}

/// @brief Executes a tool with explicit argv values and captures standard output.
/// @param args Executable followed by arguments.
/// @param output Receives captured standard output.
/// @return Child exit code, or a failure status.
/// @throws None.
int run_tool(const std::vector<std::string> &args, std::string &output)
{
    int descriptors[2];
    if (::pipe(descriptors) != 0)
        return 127;
    const pid_t child = ::fork();
    if (child == 0)
    {
        ::close(descriptors[0]);
        ::dup2(descriptors[1], STDOUT_FILENO);
        ::close(descriptors[1]);
        std::vector<char *> argv;
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    ::close(descriptors[1]);
    std::array<char, 4096> buffer{};
    ssize_t count = 0;
    while ((count = ::read(descriptors[0], buffer.data(), buffer.size())) > 0)
        output.append(buffer.data(), static_cast<std::size_t>(count));
    ::close(descriptors[0]);
    int status = 0;
    if (child < 0 || ::waitpid(child, &status, 0) < 0)
        return 127;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

/// @brief Builds a unique temporary directory for image fixtures.
/// @return An isolated test directory.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
std::filesystem::path make_temp_dir()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path =
        std::filesystem::temp_directory_path() / ("alfs-image-test-" + std::to_string(now));
    std::filesystem::create_directories(path);
    return path;
}
} // namespace

/// @brief Verifies image option parsing, initramfs archives, dry runs, and optional host-tool
/// images.
/// @return Zero when all checks pass.
/// @throws std::runtime_error If image generation fails unexpectedly.
int main()
{
    using namespace alfs::runner;
    assert(parse_disk_size_bytes("4G") == 4ULL * 1024ULL * 1024ULL * 1024ULL);
    assert(parse_disk_size_bytes("512M") == 512ULL * 1024ULL * 1024ULL);
    assert(parse_disk_size_bytes("auto") == 0);
    assert(parse_image_format("qcow2") == ImageFormat::Qcow2);
    assert(parse_boot_mode("bios") == BootMode::Bios);
    for (const auto &invalid : {"", "0M", "5T", "4.5G", "-1G"})
    {
        bool rejected = false;
        try
        {
            (void)parse_disk_size_bytes(invalid);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }
    for (const auto &invalid : {"vhd", "qcow"})
    {
        bool rejected = false;
        try
        {
            (void)parse_image_format(invalid);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }
    for (const auto &invalid : {"legacy", "secureboot"})
    {
        bool rejected = false;
        try
        {
            (void)parse_boot_mode(invalid);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }

    const auto temporary = make_temp_dir();
    try
    {
        const auto cpio_tree = temporary / "cpio-tree";
        std::filesystem::create_directories(cpio_tree / "bin");
        {
            std::ofstream init(cpio_tree / "init");
            init << "#!/bin/sh\nexec switch_root /newroot /sbin/init\n";
        }
        std::filesystem::permissions(cpio_tree / "init", std::filesystem::perms::owner_exec |
                                                             std::filesystem::perms::owner_read |
                                                             std::filesystem::perms::owner_write);
        const auto cpio_path = temporary / "test.cpio";
        ImageBuilder::write_newc_archive(cpio_tree, cpio_path);
        std::ifstream cpio(cpio_path, std::ios::binary);
        const std::string archive(std::istreambuf_iterator<char>(cpio), {});
        assert(archive.starts_with("070701"));
        assert(archive.find("TRAILER!!!") != std::string::npos);
        assert(archive.find("exec switch_root /newroot /sbin/init") != std::string::npos);

        const auto rootfs = temporary / "rootfs";
        std::filesystem::create_directories(rootfs / "boot");
        std::filesystem::create_directories(rootfs / "etc");
        std::filesystem::create_directories(rootfs / "sources");
        const auto custom_sources = rootfs / "cache/prefetched";
        std::filesystem::create_directories(custom_sources);
        std::ofstream(custom_sources / "large-source.tar").close();
        std::filesystem::resize_file(custom_sources / "large-source.tar",
                                     3ULL * 1024ULL * 1024ULL * 1024ULL);
        std::ofstream(rootfs / "boot/vmlinuz-test") << "fake kernel fixture";
        std::ofstream(rootfs / "etc/machine-id") << "test";
        std::ofstream(rootfs / "sources/excluded") << "large sources are excluded";
        const auto staged_rootfs = temporary / "staged-rootfs";
        ImageBuilder::stage_rootfs(rootfs, staged_rootfs, custom_sources);
        assert(std::filesystem::is_regular_file(staged_rootfs / "etc/machine-id"));
        assert(!std::filesystem::exists(staged_rootfs / "sources/excluded"));
        assert(!std::filesystem::exists(staged_rootfs / "cache/prefetched/large-source.tar"));
        const auto generated_initramfs = temporary / "generated-initramfs.img";
        ImageBuilder::create_newc_initramfs(rootfs, "test", generated_initramfs,
                                            "12345678-1234-4234-8234-123456789abc");
        std::ifstream compressed(generated_initramfs, std::ios::binary);
        std::array<unsigned char, 4> magic{};
        compressed.read(reinterpret_cast<char *>(magic.data()),
                        static_cast<std::streamsize>(magic.size()));
        // Always zstd now (in-process), no host compressor involved.
        assert(magic[0] == 0x28 && magic[1] == 0xb5 && magic[2] == 0x2f && magic[3] == 0xfd);
        const std::string initramfs_archive = alfs::runner::decompress_file(generated_initramfs);
        assert(initramfs_archive.starts_with("070701"));
        assert(initramfs_archive.find("exec switch_root /newroot /sbin/init") != std::string::npos);
        alfs::core::BuildPlan plan;
        plan.distro_name = "image-test";
        ImageBuilder builder;
        for (const BootMode mode : {BootMode::Hybrid, BootMode::Uefi, BootMode::Bios})
        {
            ImageBuildOptions options;
            options.rootfs_dir = rootfs;
            options.sources_dir = custom_sources;
            options.output_file = temporary / (mode == BootMode::Hybrid ? "hybrid.img"
                                               : mode == BootMode::Uefi ? "uefi.img"
                                                                        : "bios.img");
            options.disk_size = "4G";
            options.boot_mode = mode;
            options.dry_run = true;
            std::ostringstream output;
            auto *previous = std::cout.rdbuf(output.rdbuf());
            builder.build(plan, options);
            std::cout.rdbuf(previous);
            assert(output.str().find("GPT disk UUID") != std::string::npos);
            assert(output.str().find("Root partition") != std::string::npos);
            assert(output.str().find("Boot mode") != std::string::npos);
            assert(!std::filesystem::exists(options.output_file));
        }

        ImageBuildOptions automatic_size_options;
        automatic_size_options.rootfs_dir = rootfs;
        automatic_size_options.sources_dir = custom_sources;
        automatic_size_options.output_file = temporary / "automatic-size.img";
        automatic_size_options.dry_run = true;
        std::ostringstream automatic_size_output;
        auto *previous = std::cout.rdbuf(automatic_size_output.rdbuf());
        builder.build(plan, automatic_size_options);
        std::cout.rdbuf(previous);
        assert(automatic_size_output.str().find("Size: 2147483648 bytes") != std::string::npos);

        const auto plan_directory = temporary / "plan";
        alfs::core::save_build_plan(plan, plan_directory);
        std::string cli_output;
        const auto inferred_qcow_output = temporary / "inferred.qcow2";
        assert(
            run_tool({ALFS_BUILDER_PATH, "image", "--plan", plan_directory.string(), "--config",
                      (temporary / "absent.toml").string(), "--rootfs", rootfs.string(), "--output",
                      inferred_qcow_output.string(), "--size", "4G", "--boot", "uefi", "--dry-run"},
                     cli_output) == 0);
        assert(cli_output.find("Boot mode: uefi") != std::string::npos);
        assert(cli_output.find("Format: qcow2") != std::string::npos);
        assert(!std::filesystem::exists(inferred_qcow_output));

        // End to end: the GPT and the ESP are written in-process, so only
        // e2fsprogs is needed for UEFI images; BIOS boot also needs GRUB.
        const bool ext4_tools = has_tool("mkfs.ext4") && has_tool("debugfs") && has_tool("dd");
        const bool bios_tools =
            has_tool("grub-mkimage") &&
            (std::filesystem::is_regular_file("/usr/lib/grub/i386-pc/boot.img") ||
             std::filesystem::is_regular_file("/usr/lib64/grub/i386-pc/boot.img"));
        if (ext4_tools)
        {
            const auto efi = rootfs / "boot/efi/EFI/BOOT";
            std::filesystem::create_directories(efi);
            std::ofstream(efi / "BOOTX64.EFI") << "fixture EFI application";
            const auto logs = temporary / "logs";
            std::filesystem::create_directories(logs);
            std::ofstream(logs / "ownership-map.tsv") << "/etc/machine-id\t123\t456\n";
            for (const BootMode mode : {BootMode::Uefi, BootMode::Hybrid})
            {
                if (mode == BootMode::Hybrid && !bios_tools)
                    continue;
                ImageBuildOptions options;
                options.rootfs_dir = rootfs;
                options.sources_dir = custom_sources;
                options.log_dir = logs;
                options.output_file = temporary / (mode == BootMode::Uefi ? "uefi.img" : "e2e.img");
                options.disk_size = "512M";
                options.boot_mode = mode;
                options.generate_initramfs = false;
                builder.build(plan, options);

                const GptTable table = read_gpt(options.output_file);
                const std::size_t esp_index = mode == BootMode::Hybrid ? 1 : 0;
                assert(table.partitions.size() == esp_index + 2);
                if (mode == BootMode::Hybrid)
                {
                    assert(table.partitions[0].type_guid == "21686148-6449-6E6F-744E-656564454649");
                    // boot.img in the MBR points at core.img in the BIOS boot partition.
                    std::ifstream disk(options.output_file, std::ios::binary);
                    std::string mbr(512, '\0');
                    disk.read(mbr.data(), 512);
                    std::uint64_t kernel_sector = 0;
                    for (int index = 7; index >= 0; --index)
                        kernel_sector =
                            (kernel_sector << 8) |
                            static_cast<unsigned char>(mbr[0x5C + static_cast<std::size_t>(index)]);
                    assert(kernel_sector == table.partitions[0].first_lba);
                    assert(static_cast<unsigned char>(mbr[0x66]) == 0x90 &&
                           static_cast<unsigned char>(mbr[450]) == 0xEE);
                }
                const GptPartition &esp_partition = table.partitions[esp_index];
                const GptPartition &root_partition_entry = table.partitions[esp_index + 1];
                assert(esp_partition.type_guid == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B");
                assert(root_partition_entry.type_guid == "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709");
                assert(root_partition_entry.last_lba < table.last_usable_lba);

                const std::uint64_t esp_offset = esp_partition.first_lba * kDiskSectorBytes;
                const auto boot_entries =
                    list_fat_directory(options.output_file, esp_offset, "EFI/BOOT");
                const auto has_entry = [&](const std::string &name)
                {
                    return std::any_of(boot_entries.begin(), boot_entries.end(),
                                       [&](const FatDirectoryEntry &entry)
                                       { return entry.name == name; });
                };
                assert(has_entry("BOOTX64.EFI") && has_entry("grub.cfg"));
                assert(read_fat_file(options.output_file, esp_offset, "EFI/BOOT/BOOTX64.EFI") ==
                       "fixture EFI application");
                assert(read_fat_file(options.output_file, esp_offset, "EFI/BOOT/grub.cfg")
                           .find("root=PARTUUID=") != std::string::npos);

                const auto root_partition = temporary / "root-partition.ext4";
                std::string output;
                assert(run_tool({"dd", "if=" + options.output_file.string(),
                                 "of=" + root_partition.string(), "bs=512",
                                 "skip=" + std::to_string(root_partition_entry.first_lba),
                                 "count=" + std::to_string(root_partition_entry.last_lba -
                                                           root_partition_entry.first_lba + 1),
                                 "conv=sparse", "status=none"},
                                output) == 0);
                output.clear();
                assert(run_tool({"debugfs", "-R", "stat /etc/machine-id", root_partition.string()},
                                output) == 0);
                {
                    // debugfs pads these fields differently between e2fsprogs releases.
                    std::istringstream words(output);
                    std::string word, previous, owner;
                    while (words >> word)
                    {
                        if (previous == "User:" || previous == "Group:")
                            owner += previous + word;
                        previous = word;
                    }
                    assert(owner.find("User:123Group:456") != std::string::npos);
                }
                output.clear();
                // The BIOS/UEFI GRUB menu is part of the root file system.
                assert(
                    run_tool({"debugfs", "-R", "cat /boot/grub/grub.cfg", root_partition.string()},
                             output) == 0);
                assert(output.find("menuentry 'ALFS Linux'") != std::string::npos);
                output.clear();
                assert(run_tool({"debugfs", "-R", "stat /cache/prefetched/large-source.tar",
                                 root_partition.string()},
                                output) == 0);
                assert(output.find("Inode:") == std::string::npos);
                std::filesystem::remove(root_partition);
            }
        }
    }
    catch (...)
    {
        std::filesystem::remove_all(temporary);
        throw;
    }
    std::filesystem::remove_all(temporary);
    std::cout << "All image tests passed.\n";
    return 0;
}
