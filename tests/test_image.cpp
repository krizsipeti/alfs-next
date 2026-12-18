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
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestTempDir.hpp"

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
    std::array<int, 2> descriptors{};
    if (::pipe(descriptors.data()) != 0)
        return 127;
    const pid_t child = ::fork();
    if (child == 0)
    {
        ::close(descriptors[0]);
        ::dup2(descriptors[1], STDOUT_FILENO);
        ::close(descriptors[1]);
        std::vector<char *> argv;
        argv.reserve(args.size());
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

/// @brief Copies a host program into a merged-/usr test rootfs with every library it needs.
///
/// @details Libraries go flat into `usr/lib` (as on LFS), whatever multiarch
/// directory the host uses; the program interpreter is reached through an
/// absolute symbolic link at its own path when that path is not under `/lib`.
///
/// @param rootfs Test root filesystem whose `lib` and `bin` link into `usr`.
/// @param program Host program.
/// @param name Name under `usr/bin` or `usr/sbin`.
/// @param directory `usr/bin` or `usr/sbin`.
/// @throws std::runtime_error If ldd fails.
void install_host_program(const std::filesystem::path &rootfs, const std::filesystem::path &program,
                          const std::string &name, const std::string &directory)
{
    namespace fs = std::filesystem;
    const fs::path real = fs::canonical(program);
    fs::create_directories(rootfs / directory);
    fs::copy_file(real, rootfs / directory / name, fs::copy_options::overwrite_existing);
    std::string listing;
    if (run_tool({"ldd", real.string()}, listing) != 0)
        throw std::runtime_error("ldd failed for " + real.string());
    std::istringstream lines(listing);
    for (std::string line; std::getline(lines, line);)
    {
        std::istringstream words(line);
        std::string first;
        std::string arrow;
        std::string target;
        words >> first >> arrow >> target;
        const bool interpreter = first.starts_with("/");
        const fs::path source = interpreter ? fs::path(first) : fs::path(target);
        if (!source.is_absolute() || !fs::is_regular_file(source))
            continue;
        const fs::path library = rootfs / "usr/lib" / source.filename();
        if (!fs::exists(library))
            fs::copy_file(fs::canonical(source), library);
        if (interpreter && source.parent_path() != "/lib" && source.parent_path() != "/usr/lib")
        {
            const fs::path link = rootfs / source.relative_path();
            fs::create_directories(link.parent_path());
            if (!fs::exists(fs::symlink_status(link)))
                fs::create_symlink("/usr/lib" / source.filename(), link);
        }
    }
}

/// @brief Unpacks a newc archive into a directory.
/// @param archive Uncompressed newc bytes.
/// @param destination Directory to fill.
/// @return Archive member names.
/// @throws std::runtime_error If the archive is malformed.
std::set<std::string> extract_newc(const std::string &archive,
                                   const std::filesystem::path &destination)
{
    std::set<std::string> names;
    std::size_t offset = 0;
    const auto field = [&](std::size_t index)
    {
        return std::stoul(archive.substr(offset + 6 + index * 8, 8), nullptr, 16);
    };
    const auto align = [](std::size_t value)
    {
        return (value + 3) & ~std::size_t{3};
    };
    while (true)
    {
        if (archive.compare(offset, 6, "070701") != 0)
            throw std::runtime_error("bad newc header");
        const unsigned long mode = field(1);
        const std::size_t size = field(6);
        const std::size_t name_size = field(11);
        const std::string name = archive.substr(offset + 110, name_size - 1);
        const std::size_t data = align(offset + 110 + name_size);
        if (name == "TRAILER!!!")
            break;
        const std::string contents = archive.substr(data, size);
        names.insert(name);
        const auto path = destination / name;
        if ((mode & 0170000UL) == 0040000UL)
            std::filesystem::create_directories(path);
        else if ((mode & 0170000UL) == 0120000UL)
        {
            std::filesystem::create_directories(path.parent_path());
            std::filesystem::create_symlink(contents, path);
        }
        else
        {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << contents;
            ::chmod(path.c_str(), static_cast<mode_t>(mode & 07777UL));
        }
        offset = align(data + size);
    }
    return names;
}

/// @brief Reads one inode's owner, mode, and link count from an ext4 image.
/// @param partition ext4 image.
/// @param path In-filesystem path (quoted for debugfs here).
/// @return `User:<uid>Group:<gid>Mode:<mode>Links:<n>`, or empty when missing.
/// @throws None.
std::string inode_summary(const std::filesystem::path &partition, const std::string &path)
{
    std::string quoted = "\"";
    for (const char character : path)
        quoted += character == '"' ? std::string("\"\"") : std::string(1, character);
    quoted += '"';
    std::string output;
    if (run_tool({"debugfs", "-R", "stat " + quoted, partition.string()}, output) != 0 ||
        output.find("Inode:") == std::string::npos)
        return {};
    // debugfs pads these fields differently between e2fsprogs releases.
    std::istringstream words(output);
    std::string word;
    std::string previous;
    std::map<std::string, std::string> fields;
    while (words >> word)
    {
        if ((previous == "User:" || previous == "Group:" || previous == "Mode:" ||
             previous == "Links:") &&
            !fields.contains(previous))
            fields[previous] = word;
        previous = word;
    }
    return "User:" + fields["User:"] + "Group:" + fields["Group:"] + "Mode:" + fields["Mode:"] +
           "Links:" + fields["Links:"];
}

/// @brief Builds a unique temporary directory for image fixtures.
/// @return An isolated test directory.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
std::filesystem::path make_temp_dir()
{
    const auto path = alfs::test::make_temp_dir("alfs-image-test");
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
        if (std::filesystem::exists("/dev/full"))
        {
            // A full disk is an error, not an endless padding loop.
            bool full_failed = false;
            try
            {
                ImageBuilder::write_newc_archive(cpio_tree, "/dev/full");
            }
            catch (const std::runtime_error &)
            {
                full_failed = true;
            }
            assert(full_failed);
        }
        const auto fifo_tree = temporary / "fifo-tree";
        std::filesystem::create_directories(fifo_tree);
        assert(::mkfifo((fifo_tree / "pipe").c_str(), 0600) == 0);
        bool fifo_refused = false;
        try
        {
            ImageBuilder::write_newc_archive(fifo_tree, temporary / "fifo.cpio");
        }
        catch (const std::runtime_error &)
        {
            fifo_refused = true;
        }
        assert(fifo_refused);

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
        // The fallback initramfs refuses a rootfs it could not boot with.
        bool refused = false;
        try
        {
            ImageBuilder::create_newc_initramfs(rootfs, "test", temporary / "no-shell.img",
                                                "12345678-1234-4234-8234-123456789abc");
        }
        catch (const std::runtime_error &error)
        {
            refused = std::string(error.what()).find("needs sh") != std::string::npos;
        }
        assert(refused);

        // A merged-/usr rootfs (lib -> usr/lib, bin -> usr/bin) with real programs.
        const auto initramfs_rootfs = temporary / "initramfs-rootfs";
        std::filesystem::create_directories(initramfs_rootfs / "usr/lib");
        std::filesystem::create_symlink("usr/lib", initramfs_rootfs / "lib");
        std::filesystem::create_symlink("usr/bin", initramfs_rootfs / "bin");
        std::filesystem::create_symlink("usr/sbin", initramfs_rootfs / "sbin");
        install_host_program(initramfs_rootfs, "/bin/bash", "bash", "usr/bin");
        // An absolute link, resolved inside the rootfs and not on the host.
        std::filesystem::create_symlink("/bin/bash", initramfs_rootfs / "usr/bin/sh");
        for (const std::string tool : {"mount", "switch_root", "blkid", "sleep"})
        {
            std::string location;
            assert(run_tool({"sh", "-c", "command -v " + tool}, location) == 0);
            location.erase(location.find_last_not_of('\n') + 1);
            install_host_program(initramfs_rootfs, location, tool,
                                 tool == "blkid" ? "usr/sbin" : "usr/bin");
        }
        std::ofstream(initramfs_rootfs / "usr/lib/libunrelated.so.1") << "not needed";
        const auto generated_initramfs = temporary / "generated-initramfs.img";
        ImageBuilder::create_newc_initramfs(initramfs_rootfs, "test", generated_initramfs,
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
        {
            const auto unpacked = temporary / "initramfs-tree";
            const auto names = extract_newc(initramfs_archive, unpacked);
            // init mounts /proc, /sys, and /dev before anything else.
            for (const std::string directory : {"proc", "sys", "dev", "run", "newroot"})
                assert(names.contains(directory) &&
                       std::filesystem::is_directory(unpacked / directory));
            assert(names.contains("bin/sh") && !names.contains("lib/libunrelated.so.1"));
            // Only what the programs load: no copy of the whole library directory.
            std::string interpreter;
            for (const auto &name : names)
                if (name.starts_with("lib/ld-"))
                    interpreter = name;
            assert(!interpreter.empty());
            for (const std::string tool : {"sh", "mount", "switch_root", "blkid", "sleep"})
            {
                std::string listing;
                assert(run_tool({(unpacked / interpreter).string(), "--library-path",
                                 (unpacked / "lib").string(), "--list",
                                 (unpacked / "bin" / tool).string()},
                                listing) == 0);
                assert(listing.find("not found") == std::string::npos);
            }
            std::string echoed;
            assert(run_tool({(unpacked / interpreter).string(), "--library-path",
                             (unpacked / "lib").string(), (unpacked / "bin/sh").string(), "-c",
                             "echo initramfs-shell-ok"},
                            echoed) == 0);
            assert(echoed == "initramfs-shell-ok\n");
        }
        alfs::core::BuildPlan plan;
        plan.distro_name = "image-test";
        const ImageBuilder builder;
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
            const std::ostringstream output;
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
        const std::ostringstream automatic_size_output;
        auto *previous = std::cout.rdbuf(automatic_size_output.rdbuf());
        builder.build(plan, automatic_size_options);
        std::cout.rdbuf(previous);
        assert(automatic_size_output.str().find("Size: 2147483648 bytes") != std::string::npos);

        const auto plan_directory = temporary / "plan";
        alfs::core::save_build_plan(plan, plan_directory);
        std::string cli_output;
        const auto inferred_qcow_output = temporary / "inferred.qcow2";
        // An empty configuration: the command must not read a distro.toml of the working directory.
        std::ofstream(temporary / "empty.toml").close();
        assert(
            run_tool({ALFS_BUILDER_PATH, "image", "--plan", plan_directory.string(), "--config",
                      (temporary / "empty.toml").string(), "--rootfs", rootfs.string(), "--output",
                      inferred_qcow_output.string(), "--size", "4G", "--boot", "uefi", "--dry-run"},
                     cli_output) == 0);
        assert(cli_output.find("Boot mode: uefi") != std::string::npos);
        assert(cli_output.find("Format: qcow2") != std::string::npos);
        assert(!std::filesystem::exists(inferred_qcow_output));

        // The root file system type comes from the plan unless the configuration sets it.
        alfs::core::BuildPlan xfs_plan = plan;
        xfs_plan.system.root_fstype = "xfs";
        const auto xfs_plan_directory = temporary / "xfs-plan";
        alfs::core::save_build_plan(xfs_plan, xfs_plan_directory);
        cli_output.clear();
        assert(run_tool({ALFS_BUILDER_PATH, "image", "--plan", xfs_plan_directory.string(),
                         "--config", (temporary / "empty.toml").string(), "--rootfs",
                         rootfs.string(), "--output", (temporary / "xfs.img").string(), "--size",
                         "4G", "--boot", "uefi", "--dry-run"},
                        cli_output) != 0);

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
            std::ofstream(logs / "ownership-map.tsv")
                << "/etc/machine-id\t123\t456\n/etc/a \"quoted\" name\t77\t88\n";
            // Files a rootless build owns itself: only the recorded ones keep
            // their owner, everything else becomes root's.
            std::ofstream(rootfs / "etc/a \"quoted\" name") << "quoted";
            std::ofstream(rootfs / "etc/passwd") << "root:x:0:0::/root:/bin/sh\n";
            std::filesystem::create_directories(rootfs / "usr/bin");
            std::ofstream(rootfs / "usr/bin/su-tool") << "setuid fixture";
            assert(::chmod((rootfs / "usr/bin/su-tool").c_str(), 04755) == 0);
            std::ofstream(rootfs / "usr/bin/linked-a") << "hard link fixture";
            std::filesystem::create_hard_link(rootfs / "usr/bin/linked-a",
                                              rootfs / "usr/bin/linked-b");
            std::filesystem::create_directories(rootfs / "tmp");
            std::ofstream(rootfs / "tmp/scratch") << "left out";
            assert(::chmod((rootfs / "tmp").c_str(), 01777) == 0);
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
                    return std::ranges::any_of(boot_entries, [&](const FatDirectoryEntry &entry)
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
                assert(inode_summary(root_partition, "/etc/machine-id")
                           .starts_with("User:123Group:456"));
                assert(inode_summary(root_partition, "/etc/a \"quoted\" name")
                           .starts_with("User:77Group:88"));
                assert(inode_summary(root_partition, "/etc/passwd").starts_with("User:0Group:0"));
                assert(inode_summary(root_partition, "/").starts_with("User:0Group:0"));
                assert(inode_summary(root_partition, "/usr/bin/su-tool") ==
                       "User:0Group:0Mode:04755Links:1");
                assert(inode_summary(root_partition, "/usr/bin/linked-b").ends_with("Links:2"));
                assert(inode_summary(root_partition, "/tmp") == "User:0Group:0Mode:01777Links:2");
                assert(inode_summary(root_partition, "/tmp/scratch").empty());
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

            // A failing build leaves an existing image alone and no partial file behind.
            const auto kept = temporary / "kept.img";
            std::ofstream(kept) << "previous image";
            std::ofstream(rootfs / "etc/line\nbreak") << "debugfs scripts are line based";
            ImageBuildOptions failing;
            failing.rootfs_dir = rootfs;
            failing.sources_dir = custom_sources;
            failing.log_dir = logs;
            failing.output_file = kept;
            failing.disk_size = "512M";
            failing.boot_mode = BootMode::Uefi;
            failing.generate_initramfs = false;
            bool failed = false;
            try
            {
                builder.build(plan, failing);
            }
            catch (const std::runtime_error &)
            {
                failed = true;
            }
            assert(failed);
            std::ifstream kept_input(kept);
            assert(std::string(std::istreambuf_iterator<char>(kept_input), {}) == "previous image");
            for (const auto &entry : std::filesystem::directory_iterator(temporary))
                assert(!entry.path().filename().string().starts_with(".alfs-image-"));
            std::filesystem::remove(rootfs / "etc/line\nbreak");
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
