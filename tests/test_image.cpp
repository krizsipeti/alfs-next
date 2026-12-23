#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/ImageBuilder.hpp"

#include <algorithm>
#include <array>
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

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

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

/// @brief Checks that an automatic disk size is rounded up to a whole MiB, so the image holds
///        whole sectors and its backup GPT header stays in the last one.
/// @throws std::runtime_error If a check fails.
void test_automatic_size_whole_mebibytes()
{
    using namespace alfs::runner;
    const alfs::test::TempDir temporary("alfs-image-size");
    const std::filesystem::path rootfs = temporary.path() / "rootfs";
    std::filesystem::create_directories(rootfs / "boot");
    std::filesystem::create_directories(rootfs / "etc");
    const std::string kernel = "fake kernel fixture";
    const std::string machine_id = "test";
    std::ofstream(rootfs / "boot/vmlinuz-test") << kernel;
    std::ofstream(rootfs / "etc/machine-id") << machine_id;
    // A sparse file: the estimate adds file sizes, so the fixture takes no disk space.
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr std::uint64_t kLarge = (1536 * kMiB) + 12345;
    std::ofstream(rootfs / "large.bin").close();
    std::filesystem::resize_file(rootfs / "large.bin", kLarge);

    ImageBuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.output_file = temporary.path() / "automatic-size.img";
    options.dry_run = true;
    alfs::core::BuildPlan plan;
    plan.distro_name = "image-size-test";
    const std::ostringstream output;
    auto *previous = std::cout.rdbuf(output.rdbuf());
    try
    {
        ImageBuilder::build(plan, options);
    }
    catch (...)
    {
        std::cout.rdbuf(previous);
        throw;
    }
    std::cout.rdbuf(previous);

    const std::uint64_t used = kLarge + kernel.size() + machine_id.size();
    const std::uint64_t estimate = used + (used / 4) + (512 * kMiB);
    const std::uint64_t expected = (estimate + kMiB - 1) / kMiB * kMiB;
    require(estimate % kMiB != 0, "the fixture's estimate is not a whole MiB");
    require(output.str().find("Size: " + std::to_string(expected) + " bytes") != std::string::npos,
            "an automatic size is rounded up to a whole MiB: " + output.str());
}

/// @brief Verifies image option parsing, initramfs archives, dry runs, and optional host-tool
///        images.
/// @throws std::runtime_error If image generation fails unexpectedly or a check fails.
void test_images()
{
    using namespace alfs::runner;
    require(parse_disk_size_bytes("4G") == 4ULL * 1024ULL * 1024ULL * 1024ULL, "4G is 4 GiB");
    require(parse_disk_size_bytes("512M") == 512ULL * 1024ULL * 1024ULL, "512M is 512 MiB");
    require(parse_disk_size_bytes("auto") == 0, "auto is size 0");
    require(parse_image_format("qcow2") == ImageFormat::Qcow2, "qcow2 is a known format");
    require(parse_boot_mode("bios") == BootMode::Bios, "bios is a known boot mode");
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
        require(rejected, "an invalid disk size is rejected");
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
        require(rejected, "an unknown image format is rejected");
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
        require(rejected, "an unknown boot mode is rejected");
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
        require(archive.starts_with("070701"), "the archive starts with the newc magic");
        require(archive.find("TRAILER!!!") != std::string::npos,
                "the archive ends with its trailer");
        require(archive.find("exec switch_root /newroot /sbin/init") != std::string::npos,
                "the archive holds the init script");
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
            require(full_failed, "writing the archive to a full disk fails");
        }
        const auto fifo_tree = temporary / "fifo-tree";
        std::filesystem::create_directories(fifo_tree);
        require(::mkfifo((fifo_tree / "pipe").c_str(), 0600) == 0, "the FIFO fixture is created");
        bool fifo_refused = false;
        try
        {
            ImageBuilder::write_newc_archive(fifo_tree, temporary / "fifo.cpio");
        }
        catch (const std::runtime_error &)
        {
            fifo_refused = true;
        }
        require(fifo_refused, "a FIFO in the tree is refused");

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
        require(std::filesystem::is_regular_file(staged_rootfs / "etc/machine-id"),
                "staging creates /etc/machine-id");
        require(!std::filesystem::exists(staged_rootfs / "sources/excluded"),
                "staging leaves out the sources directory");
        require(!std::filesystem::exists(staged_rootfs / "cache/prefetched/large-source.tar"),
                "staging leaves out the configured sources directory below the rootfs");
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
        require(refused, "the fallback initramfs refuses a rootfs without sh");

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
            require(run_tool({"sh", "-c", "command -v " + tool}, location) == 0,
                    "the host has the tools the initramfs needs");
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
        require(magic[0] == 0x28 && magic[1] == 0xb5 && magic[2] == 0x2f && magic[3] == 0xfd,
                "the initramfs is zstd-compressed");
        const std::string initramfs_archive = alfs::runner::decompress_file(generated_initramfs);
        require(initramfs_archive.starts_with("070701"),
                "the decompressed initramfs is a newc archive");
        require(initramfs_archive.find("exec switch_root /newroot /sbin/init") != std::string::npos,
                "the initramfs holds the init script");
        {
            const auto unpacked = temporary / "initramfs-tree";
            const auto names = extract_newc(initramfs_archive, unpacked);
            // init mounts /proc, /sys, and /dev before anything else.
            for (const std::string directory : {"proc", "sys", "dev", "run", "newroot"})
                require(names.contains(directory) &&
                            std::filesystem::is_directory(unpacked / directory),
                        "the initramfs has its mount points");
            require(names.contains("bin/sh") && !names.contains("lib/libunrelated.so.1"),
                    "the initramfs has sh but no unrelated library");
            // Only what the programs load: no copy of the whole library directory.
            std::string interpreter;
            for (const auto &name : names)
                if (name.starts_with("lib/ld-"))
                    interpreter = name;
            require(!interpreter.empty(), "the initramfs has a dynamic loader");
            for (const std::string tool : {"sh", "mount", "switch_root", "blkid", "sleep"})
            {
                std::string listing;
                require(run_tool({(unpacked / interpreter).string(), "--library-path",
                                  (unpacked / "lib").string(), "--list",
                                  (unpacked / "bin" / tool).string()},
                                 listing) == 0,
                        "ld.so lists the libraries of an initramfs program");
                require(listing.find("not found") == std::string::npos,
                        "every library of an initramfs program is inside the tree");
            }
            std::string echoed;
            require(run_tool({(unpacked / interpreter).string(), "--library-path",
                              (unpacked / "lib").string(), (unpacked / "bin/sh").string(), "-c",
                              "echo initramfs-shell-ok"},
                             echoed) == 0,
                    "the initramfs shell runs with the tree's libraries");
            require(echoed == "initramfs-shell-ok\n", "the initramfs shell prints its output");
        }
        alfs::core::BuildPlan plan;
        plan.distro_name = "image-test";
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
            ImageBuilder::build(plan, options);
            std::cout.rdbuf(previous);
            require(output.str().find("GPT disk UUID") != std::string::npos,
                    "the dry run shows the GPT disk UUID");
            require(output.str().find("Root partition") != std::string::npos,
                    "the dry run shows the root partition");
            require(output.str().find("Boot mode") != std::string::npos,
                    "the dry run shows the boot mode");
            require(!std::filesystem::exists(options.output_file), "the dry run writes no image");
        }

        // A 32-bit x86 system boots through the BIOS only: no ESP, and UEFI is refused.
        for (const std::string arch : {"i686", "i586"})
        {
            for (const BootMode mode : {BootMode::Hybrid, BootMode::Bios, BootMode::Uefi})
            {
                ImageBuildOptions options;
                options.rootfs_dir = rootfs;
                options.sources_dir = custom_sources;
                options.output_file = temporary / "x86-32.img";
                options.disk_size = "4G";
                options.boot_mode = mode;
                options.target_arch = arch;
                options.dry_run = true;
                const std::ostringstream output;
                auto *previous = std::cout.rdbuf(output.rdbuf());
                std::string refusal;
                try
                {
                    ImageBuilder::build(plan, options);
                }
                catch (const std::runtime_error &error)
                {
                    refusal = error.what();
                }
                std::cout.rdbuf(previous);
                if (mode == BootMode::Uefi)
                {
                    require(refusal.find("boots through the BIOS only") != std::string::npos &&
                                refusal.find("target_arch " + arch) != std::string::npos,
                            "a UEFI image of a 32-bit x86 system is refused: " + refusal);
                    continue;
                }
                require(refusal.empty(),
                        "a BIOS image of a 32-bit x86 system is built: " + refusal);
                require(output.str().find("[IMAGE] BIOS partition: start=") != std::string::npos &&
                            output.str().find("[IMAGE] ESP partition: none") != std::string::npos,
                        "a 32-bit x86 image has a BIOS boot partition and no ESP");
                require(output.str().find("grub-mkstandalone") == std::string::npos,
                        "a 32-bit x86 image needs no EFI loader");
            }
        }

        ImageBuildOptions automatic_size_options;
        automatic_size_options.rootfs_dir = rootfs;
        automatic_size_options.sources_dir = custom_sources;
        automatic_size_options.output_file = temporary / "automatic-size.img";
        automatic_size_options.dry_run = true;
        const std::ostringstream automatic_size_output;
        auto *previous = std::cout.rdbuf(automatic_size_output.rdbuf());
        ImageBuilder::build(plan, automatic_size_options);
        std::cout.rdbuf(previous);
        require(automatic_size_output.str().find("Size: 2147483648 bytes") != std::string::npos,
                "an automatic size gives a 2 GiB image");

        // A rootfs alfs-next built is not imaged without the owners its build recorded; the
        // dry run already refuses logs that hold neither the map nor the checkpoint.
        require(!std::filesystem::exists(rootfs / "var"), "the image fixture has no /var");
        std::filesystem::create_directories(rootfs / "var/lib/alfs");
        std::ofstream(rootfs / "var/lib/alfs/installed.json") << "{}";
        ImageBuildOptions ownerless_options = automatic_size_options;
        ownerless_options.log_dir = temporary / "missing-logs";
        std::string refusal;
        try
        {
            ImageBuilder::build(plan, ownerless_options);
        }
        catch (const std::runtime_error &error)
        {
            refusal = error.what();
        }
        require(refusal.find("missing-logs holds no ownership-map.tsv and no build-state.json") !=
                    std::string::npos,
                "an image of a rootfs alfs-next built needs the logs of its build");
        // A rootfs with its own ownership map needs no logs.
        std::ofstream(rootfs / "var/lib/alfs/ownership-map.tsv") << "/etc/passwd\t0\t0\n";
        ImageBuilder::build(plan, ownerless_options);
        std::filesystem::remove_all(rootfs / "var");

        const auto plan_directory = temporary / "plan";
        alfs::core::save_build_plan(plan, plan_directory);
        std::string cli_output;
        const auto inferred_qcow_output = temporary / "inferred.qcow2";
        // An empty configuration: the command must not read a distro.toml of the working directory.
        std::ofstream(temporary / "empty.toml").close();
        require(
            run_tool({ALFS_BUILDER_PATH, "image", "--plan", plan_directory.string(), "--config",
                      (temporary / "empty.toml").string(), "--rootfs", rootfs.string(), "--output",
                      inferred_qcow_output.string(), "--size", "4G", "--boot", "uefi", "--dry-run"},
                     cli_output) == 0,
            "image --dry-run succeeds with an empty configuration");
        require(cli_output.find("Boot mode: uefi") != std::string::npos,
                "image takes the boot mode from --boot");
        require(cli_output.find("Format: qcow2") != std::string::npos,
                "image takes the format from the .qcow2 suffix");
        require(!std::filesystem::exists(inferred_qcow_output), "image --dry-run writes no image");

        // The plan's 32-bit architecture turns the default hybrid layout into a BIOS image.
        alfs::core::BuildPlan plan32 = plan;
        plan32.target_arch = "i686";
        alfs::core::save_build_plan(plan32, temporary / "plan32");
        cli_output.clear();
        require(
            run_tool({ALFS_BUILDER_PATH, "image", "--plan", (temporary / "plan32").string(),
                      "--config", (temporary / "empty.toml").string(), "--rootfs", rootfs.string(),
                      "--output", (temporary / "i686.img").string(), "--size", "4G", "--dry-run"},
                     cli_output) == 0,
            "image --dry-run of an i686 plan succeeds");
        require(cli_output.find("[NOTE]  A 32-bit x86 system (target_arch i686) boots through "
                                "the BIOS only") != std::string::npos &&
                    cli_output.find("Boot mode: bios") != std::string::npos &&
                    cli_output.find("ESP partition: none") != std::string::npos,
                "an i686 plan gets a BIOS image without an ESP: " + cli_output);
        // The refusal itself (on stderr) is checked with ImageBuilder above.
        cli_output.clear();
        require(run_tool({ALFS_BUILDER_PATH, "image", "--plan", (temporary / "plan32").string(),
                          "--config", (temporary / "empty.toml").string(), "--rootfs",
                          rootfs.string(), "--output", (temporary / "i686.img").string(), "--size",
                          "4G", "--boot", "uefi", "--dry-run"},
                         cli_output) != 0 &&
                    cli_output.find("[IMAGE]") == std::string::npos,
                "image --boot uefi of an i686 plan is refused: " + cli_output);

        // The root file system type comes from the plan unless the configuration sets it.
        alfs::core::BuildPlan xfs_plan = plan;
        xfs_plan.system.root_fstype = "xfs";
        const auto xfs_plan_directory = temporary / "xfs-plan";
        alfs::core::save_build_plan(xfs_plan, xfs_plan_directory);
        cli_output.clear();
        require(
            run_tool({ALFS_BUILDER_PATH, "image", "--plan", xfs_plan_directory.string(), "--config",
                      (temporary / "empty.toml").string(), "--rootfs", rootfs.string(), "--output",
                      (temporary / "xfs.img").string(), "--size", "4G", "--boot", "uefi",
                      "--dry-run"},
                     cli_output) != 0,
            "image takes xfs as root_fstype from the plan when the configuration does not set it");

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
            const std::string recorded_owners =
                "/etc/machine-id\t123\t456\n/etc/a \"quoted\" name\t77\t88\n";
            std::ofstream(logs / "ownership-map.tsv") << recorded_owners;
            // Files a rootless build owns itself: only the recorded ones keep
            // their owner, everything else becomes root's.
            std::ofstream(rootfs / "etc/a \"quoted\" name") << "quoted";
            std::ofstream(rootfs / "etc/passwd") << "root:x:0:0::/root:/bin/sh\n";
            std::filesystem::create_directories(rootfs / "usr/bin");
            std::ofstream(rootfs / "usr/bin/su-tool") << "setuid fixture";
            require(::chmod((rootfs / "usr/bin/su-tool").c_str(), 04755) == 0,
                    "the set-user-ID fixture is made");
            std::ofstream(rootfs / "usr/bin/linked-a") << "hard link fixture";
            std::filesystem::create_hard_link(rootfs / "usr/bin/linked-a",
                                              rootfs / "usr/bin/linked-b");
            std::filesystem::create_directories(rootfs / "tmp");
            std::ofstream(rootfs / "tmp/scratch") << "left out";
            require(::chmod((rootfs / "tmp").c_str(), 01777) == 0,
                    "the sticky /tmp fixture is made");
            /// @brief One end-to-end image: its boot mode, where the recorded owners are, and
            /// its file name.
            struct ImageRun
            {
                BootMode mode;
                bool own_map;
                const char *image;
            };
            // A build made before the ownership map moved into the rootfs left it in its logs;
            // a newer rootfs carries its own map, and its logs are not needed.
            for (const ImageRun &run :
                 {ImageRun{.mode = BootMode::Uefi, .own_map = false, .image = "uefi.img"},
                  ImageRun{.mode = BootMode::Uefi, .own_map = true, .image = "uefi-own-map.img"},
                  ImageRun{.mode = BootMode::Hybrid, .own_map = true, .image = "e2e.img"}})
            {
                const BootMode mode = run.mode;
                if (mode == BootMode::Hybrid && !bios_tools)
                    continue;
                if (run.own_map)
                {
                    std::filesystem::create_directories(rootfs / "var/lib/alfs");
                    std::ofstream(rootfs / "var/lib/alfs/ownership-map.tsv") << recorded_owners;
                }
                ImageBuildOptions options;
                options.rootfs_dir = rootfs;
                options.sources_dir = custom_sources;
                options.log_dir = run.own_map ? temporary / "no-logs" : logs;
                options.output_file = temporary / run.image;
                options.disk_size = "512M";
                options.boot_mode = mode;
                options.generate_initramfs = false;
                ImageBuilder::build(plan, options);

                const GptTable table = read_gpt(options.output_file);
                const std::size_t esp_index = mode == BootMode::Hybrid ? 1 : 0;
                require(table.partitions.size() == esp_index + 2,
                        "the image has the ESP and the root partition, and a BIOS boot partition "
                        "for hybrid");
                if (mode == BootMode::Hybrid)
                {
                    require(table.partitions[0].type_guid == "21686148-6449-6E6F-744E-656564454649",
                            "the first hybrid partition is the BIOS boot partition");
                    // boot.img in the MBR points at core.img in the BIOS boot partition.
                    std::ifstream disk(options.output_file, std::ios::binary);
                    std::string mbr(512, '\0');
                    disk.read(mbr.data(), 512);
                    std::uint64_t kernel_sector = 0;
                    for (int index = 7; index >= 0; --index)
                        kernel_sector =
                            (kernel_sector << 8) |
                            static_cast<unsigned char>(mbr[0x5C + static_cast<std::size_t>(index)]);
                    require(
                        kernel_sector == table.partitions[0].first_lba,
                        "the MBR boot code points at the core image in the BIOS boot partition");
                    require(static_cast<unsigned char>(mbr[0x66]) == 0x90 &&
                                static_cast<unsigned char>(mbr[450]) == 0xEE,
                            "the MBR has the boot code and a protective GPT entry");
                }
                const GptPartition &esp_partition = table.partitions[esp_index];
                const GptPartition &root_partition_entry = table.partitions[esp_index + 1];
                require(esp_partition.type_guid == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
                        "the ESP has the EFI system partition type");
                require(root_partition_entry.type_guid == "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709",
                        "the root partition has the Linux root type");
                require(root_partition_entry.last_lba < table.last_usable_lba,
                        "the root partition ends before the last usable sector");

                const std::uint64_t esp_offset = esp_partition.first_lba * kDiskSectorBytes;
                const auto boot_entries =
                    list_fat_directory(options.output_file, esp_offset, "EFI/BOOT");
                const auto has_entry = [&](const std::string &name)
                {
                    return std::ranges::any_of(boot_entries, [&](const FatDirectoryEntry &entry)
                                               { return entry.name == name; });
                };
                require(has_entry("BOOTX64.EFI") && has_entry("grub.cfg"),
                        "the ESP holds BOOTX64.EFI and grub.cfg");
                require(read_fat_file(options.output_file, esp_offset, "EFI/BOOT/BOOTX64.EFI") ==
                            "fixture EFI application",
                        "the ESP holds the EFI application");
                require(read_fat_file(options.output_file, esp_offset, "EFI/BOOT/grub.cfg")
                                .find("root=PARTUUID=") != std::string::npos,
                        "grub.cfg names the root partition by PARTUUID");

                const auto root_partition = temporary / "root-partition.ext4";
                std::string output;
                require(run_tool({"dd", "if=" + options.output_file.string(),
                                  "of=" + root_partition.string(), "bs=512",
                                  "skip=" + std::to_string(root_partition_entry.first_lba),
                                  "count=" + std::to_string(root_partition_entry.last_lba -
                                                            root_partition_entry.first_lba + 1),
                                  "conv=sparse", "status=none"},
                                 output) == 0,
                        "the root partition can be copied out");
                require(inode_summary(root_partition, "/etc/machine-id")
                            .starts_with("User:123Group:456"),
                        "a recorded owner is applied");
                require(inode_summary(root_partition, "/etc/a \"quoted\" name")
                            .starts_with("User:77Group:88"),
                        "a recorded owner of a name with a quote is applied");
                require(inode_summary(root_partition, "/etc/passwd").starts_with("User:0Group:0"),
                        "an unrecorded file belongs to root");
                require(inode_summary(root_partition, "/").starts_with("User:0Group:0"),
                        "the root directory belongs to root");
                require(inode_summary(root_partition, "/usr/bin/su-tool") ==
                            "User:0Group:0Mode:04755Links:1",
                        "a set-user-ID file keeps its mode");
                require(inode_summary(root_partition, "/usr/bin/linked-b").ends_with("Links:2"),
                        "a hard link keeps its link count");
                require(inode_summary(root_partition, "/tmp") == "User:0Group:0Mode:01777Links:2",
                        "/tmp is an empty 01777 directory");
                require(inode_summary(root_partition, "/tmp/scratch").empty(),
                        "the contents of /tmp are left out");
                output.clear();
                // The BIOS/UEFI GRUB menu is part of the root file system.
                require(
                    run_tool({"debugfs", "-R", "cat /boot/grub/grub.cfg", root_partition.string()},
                             output) == 0,
                    "debugfs reads the GRUB menu");
                require(output.find("menuentry 'ALFS Linux'") != std::string::npos,
                        "the GRUB menu has the ALFS Linux entry");
                output.clear();
                require(run_tool({"debugfs", "-R", "stat /cache/prefetched/large-source.tar",
                                  root_partition.string()},
                                 output) == 0,
                        "debugfs can stat inside the root partition");
                require(output.find("Inode:") == std::string::npos,
                        "the prefetched sources are left out of the image");
                std::filesystem::remove(root_partition);
            }
            std::filesystem::remove_all(rootfs / "var");

            if (bios_tools)
            {
                // A 32-bit x86 image: the BIOS boot partition and the x86 root type, no ESP.
                ImageBuildOptions options;
                options.rootfs_dir = rootfs;
                options.sources_dir = custom_sources;
                options.log_dir = logs;
                options.output_file = temporary / "i686.img";
                options.disk_size = "512M";
                options.boot_mode = BootMode::Bios;
                options.target_arch = "i686";
                options.generate_initramfs = false;
                ImageBuilder::build(plan, options);
                const GptTable table = read_gpt(options.output_file);
                require(table.partitions.size() == 2 &&
                            table.partitions[0].type_guid ==
                                "21686148-6449-6E6F-744E-656564454649" &&
                            table.partitions[1].type_guid == "44479540-F297-41B2-9AF7-D131D5F0458A",
                        "an i686 image has the BIOS boot partition and an x86 root partition");
                std::filesystem::remove(options.output_file);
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
                ImageBuilder::build(plan, failing);
            }
            catch (const std::runtime_error &)
            {
                failed = true;
            }
            require(failed, "a file name with a line break fails the build");
            std::ifstream kept_input(kept);
            require(std::string(std::istreambuf_iterator<char>(kept_input), {}) == "previous image",
                    "a failed build keeps the existing image");
            for (const auto &entry : std::filesystem::directory_iterator(temporary))
                require(!entry.path().filename().string().starts_with(".alfs-image-"),
                        "a failed build leaves no partial image behind");
            std::filesystem::remove(rootfs / "etc/line\nbreak");
        }
    }
    catch (...)
    {
        std::filesystem::remove_all(temporary);
        throw;
    }
    std::filesystem::remove_all(temporary);
}
} // namespace

/// @brief Runs the image test cases.
/// @param argc Argument count.
/// @param argv Arguments: case filters and `--list`.
/// @return Zero when every selected case passes, 77 when the filter selects none.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("images", test_images);
    cases.run("automatic size in whole mebibytes", test_automatic_size_whole_mebibytes);
    return cases.finish();
}
