#include "alfs/runner/DiskImage.hpp"
#include "alfs/runner/HostTools.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
/// @brief Throws when @p condition is false (works with NDEBUG builds).
/// @param condition Checked condition.
/// @param message Failure description.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

/// @brief Tells whether @p action throws std::runtime_error.
/// @param action Callable to run.
/// @return True when it threw.
/// @throws None.
template <typename Action>
bool throws(const Action &action)
{
    try
    {
        action();
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief Creates a sparse file of @p size bytes.
/// @param path File to create.
/// @param size Size in bytes.
/// @throws std::runtime_error If it cannot be created.
void sparse_file(const fs::path &path, std::uint64_t size)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.seekp(static_cast<std::streamoff>(size - 1));
    file.put('\0');
    if (!file)
        throw std::runtime_error("cannot create " + path.string());
}

/// @brief Writes a text file.
/// @param path File to write.
/// @param text Content.
/// @throws None.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

/// @brief Runs a shell command and returns its output (empty on failure).
/// @param command Shell command.
/// @return Standard output.
/// @throws None.
std::string run(const std::string &command)
{
    std::string output;
    if (FILE *pipe = ::popen(command.c_str(), "r"))
    {
        std::array<char, 512> buffer{};
        while (std::fgets(buffer.data(), buffer.size(), pipe) != nullptr)
            output += buffer.data();
        if (::pclose(pipe) != 0)
            output.clear();
    }
    return output;
}
} // namespace

/// @brief Verifies the GPT writer and the FAT32 builder without host tools.
/// @return Zero on success.
int main()
{
    const fs::path root = alfs::test::make_temp_dir("alfs-next-disk");
    fs::create_directories(root);

    require(crc32_ieee("123456789", 9) == 0xCBF43926U, "CRC-32 check value");
    const auto esp_type = guid_to_bytes("c12a7328-f81f-11d2-ba4b-00a0c93ec93b");
    require(esp_type[0] == 0x28 && esp_type[1] == 0x73 && esp_type[3] == 0xC1 &&
                esp_type[4] == 0x1F && esp_type[6] == 0xD2 && esp_type[8] == 0xBA &&
                esp_type[15] == 0x3B,
            "GUIDs are stored mixed-endian");
    require(guid_to_string(esp_type) == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "GUIDs round-trip");
    require(throws([] { (void)guid_to_bytes("not-a-guid"); }), "malformed GUIDs are refused");

    // GPT: protective MBR, both tables, CRCs; the MBR boot code is kept.
    const std::uint64_t total_sectors = 128ULL * 1024 * 1024 / kDiskSectorBytes;
    const fs::path image = root / "disk.img";
    sparse_file(image, total_sectors * kDiskSectorBytes);
    {
        std::fstream file(image, std::ios::binary | std::ios::in | std::ios::out);
        const std::string boot_code(440, '\xAB');
        file.write(boot_code.data(), static_cast<std::streamsize>(boot_code.size()));
    }
    const std::uint64_t esp_first = 4096;
    const std::uint64_t esp_last = esp_first + 64ULL * 2048 - 1;
    const std::vector<GptPartition> partitions = {
        {"21686148-6449-6E6F-744E-656564454649", "11111111-2222-3333-4444-555555555555", 2048, 4095,
         "BIOS boot", 0},
        {"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "66666666-7777-8888-9999-AAAAAAAAAAAA", esp_first,
         esp_last, "EFI System", 0},
        {"4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709", "BBBBBBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF",
         esp_last + 1, total_sectors - 2048 - 1, "alfs-root", 0}};
    write_gpt(image, total_sectors, "01234567-89AB-CDEF-0123-456789ABCDEF", partitions);
    const GptTable table = read_gpt(image);
    require(table.disk_guid == "01234567-89AB-CDEF-0123-456789ABCDEF" &&
                table.first_usable_lba == 34 && table.last_usable_lba == total_sectors - 34 &&
                table.partitions.size() == 3,
            "the GPT reads back");
    for (std::size_t index = 0; index < partitions.size(); ++index)
        require(table.partitions[index].type_guid == partitions[index].type_guid &&
                    table.partitions[index].unique_guid == partitions[index].unique_guid &&
                    table.partitions[index].first_lba == partitions[index].first_lba &&
                    table.partitions[index].last_lba == partitions[index].last_lba &&
                    table.partitions[index].name == partitions[index].name,
                "partition " + std::to_string(index + 1) + " reads back");
    {
        std::ifstream file(image, std::ios::binary);
        std::string head(512, '\0');
        file.read(head.data(), 512);
        require(head.substr(0, 440) == std::string(440, '\xAB') &&
                    static_cast<unsigned char>(head[450]) == 0xEE &&
                    static_cast<unsigned char>(head[510]) == 0x55,
                "the protective MBR keeps the boot code area");
    }
    require(throws(
                [&]
                {
                    write_gpt(image, total_sectors, "01234567-89AB-CDEF-0123-456789ABCDEF",
                              {partitions[0],
                               {partitions[1].type_guid, partitions[1].unique_guid, 4000, 5000,
                                "overlap", 0}});
                }),
            "overlapping partitions are refused");
    require(throws(
                [&]
                {
                    write_gpt(image, total_sectors, "01234567-89AB-CDEF-0123-456789ABCDEF",
                              {{partitions[0].type_guid, partitions[0].unique_guid, 2048,
                                total_sectors - 1, "too-far", 0}});
                }),
            "partitions over the backup GPT are refused");

    // FAT32 ESP inside the image.
    const fs::path payload = root / "payload";
    write_file(payload / "BOOTX64.EFI", std::string(70000, 'E'));
    write_file(payload / "vmlinuz-6.12.5-lfs", "kernel image\n");
    write_file(payload / "grub.cfg", "set timeout=5\n");
    write_file(payload / "empty", "");
    FatImageBuilder fat;
    fat.add_directory("EFI/BOOT");
    fat.add_file("EFI/BOOT/BOOTX64.EFI", payload / "BOOTX64.EFI");
    fat.add_file("EFI/BOOT/grub.cfg", payload / "grub.cfg");
    fat.add_file("vmlinuz-6.12.5-lfs", payload / "vmlinuz-6.12.5-lfs");
    fat.add_file("empty", payload / "empty");
    for (int index = 0; index < 40; ++index)
        fat.add_file("many/a rather long file name number " + std::to_string(index) + ".txt",
                     payload / "grub.cfg");
    const std::uint64_t esp_offset = esp_first * kDiskSectorBytes;
    const std::uint64_t esp_bytes = (esp_last - esp_first + 1) * kDiskSectorBytes;
    fat.write(image, esp_offset, esp_bytes, "ALFS-EFI", 0x1234ABCD);

    const auto top = list_fat_directory(image, esp_offset, "");
    const auto has = [](const std::vector<FatDirectoryEntry> &entries, const std::string &name)
    {
        return std::ranges::any_of(entries, [&name](const FatDirectoryEntry &entry)
                                   { return entry.name == name; });
    };
    require(has(top, "EFI") && has(top, "vmlinuz-6.12.5-lfs") && has(top, "empty") &&
                has(top, "many"),
            "the root directory lists long names");
    const auto boot = list_fat_directory(image, esp_offset, "EFI/BOOT");
    require(has(boot, "BOOTX64.EFI") && has(boot, "grub.cfg"), "nested directories list");
    require(read_fat_file(image, esp_offset, "efi/boot/bootx64.efi") == std::string(70000, 'E') &&
                read_fat_file(image, esp_offset, "EFI/BOOT/grub.cfg") == "set timeout=5\n" &&
                read_fat_file(image, esp_offset, "vmlinuz-6.12.5-lfs") == "kernel image\n" &&
                read_fat_file(image, esp_offset, "empty").empty(),
            "file contents read back (multi-cluster, case-insensitive)");
    const auto many = list_fat_directory(image, esp_offset, "many");
    require(many.size() == 40 && has(many, "a rather long file name number 39.txt") &&
                read_fat_file(image, esp_offset, "many/a rather long file name number 17.txt") ==
                    "set timeout=5\n",
            "directories spanning several clusters work");
    require(read_gpt(image).partitions.size() == 3, "the ESP stays inside its partition");

    {
        // A FAT entry that points back to its own cluster is reported, not
        // followed until memory runs out.
        const fs::path looped = root / "looped.img";
        fs::copy_file(image, looped);
        std::fstream patch(looped, std::ios::in | std::ios::out | std::ios::binary);
        std::array<unsigned char, 512> boot{};
        patch.seekg(static_cast<std::streamoff>(esp_offset));
        patch.read(reinterpret_cast<char *>(boot.data()), boot.size());
        const std::uint64_t bytes_per_sector = boot[11] | (boot[12] << 8);
        const std::uint64_t reserved = boot[14] | (boot[15] << 8);
        const std::uint32_t root_cluster = boot[44] | (boot[45] << 8) | (boot[46] << 16) |
                                           (static_cast<std::uint32_t>(boot[47]) << 24);
        const std::array<unsigned char, 4> self{static_cast<unsigned char>(root_cluster),
                                                static_cast<unsigned char>(root_cluster >> 8),
                                                static_cast<unsigned char>(root_cluster >> 16),
                                                static_cast<unsigned char>(root_cluster >> 24)};
        patch.seekp(static_cast<std::streamoff>(esp_offset + reserved * bytes_per_sector +
                                                root_cluster * 4ULL));
        patch.write(reinterpret_cast<const char *>(self.data()), self.size());
        patch.close();
        require(throws([&] { (void)list_fat_directory(looped, esp_offset, ""); }),
                "a looping FAT chain is refused");
    }

    require(throws([&] { fat.write(image, esp_offset, 32ULL * 1024 * 1024, "SMALL", 1); }),
            "a 32 MiB volume is too small for FAT32");
    FatImageBuilder invalid;
    require(throws([&] { invalid.add_directory("bad:name"); }), "invalid FAT names are refused");

    // GRUB BIOS embedding with synthetic boot.img/core.img in GRUB's layout.
    {
        std::string boot(512, '\x11');
        boot[0x66] = '\xEB';
        boot[0x67] = '\x05';
        boot[510] = '\x55';
        boot[511] = '\xAA';
        write_file(payload / "boot.img", boot);
        std::string core(3 * 512 + 100, '\x22');
        for (std::size_t index = 0x1E8; index < 0x200; ++index)
            core[index] = '\0';
        core[0x1FE] = '\x20'; // default block list segment 0x820
        core[0x1FF] = '\x08';
        write_file(payload / "core.img", core);
        install_grub_bios(image, payload / "boot.img", payload / "core.img", 2048, 2048);
        std::ifstream file(image, std::ios::binary);
        std::string mbr(512, '\0');
        file.read(mbr.data(), 512);
        std::string first(std::size_t{512} * 4, '\0');
        file.seekg(std::streamoff{2048} * 512);
        file.read(first.data(), static_cast<std::streamsize>(first.size()));
        const auto byte = [](const std::string &text, std::size_t at)
        {
            return static_cast<unsigned>(static_cast<unsigned char>(text[at]));
        };
        require(byte(mbr, 0) == 0x11 && byte(mbr, 0x5C) == 0x00 && byte(mbr, 0x5D) == 0x08 &&
                    byte(mbr, 0x5E) == 0 && byte(mbr, 0x66) == 0x90 && byte(mbr, 0x67) == 0x90,
                "boot.img is patched with the core.img sector and the drive-check NOPs");
        require(byte(mbr, 4) == 0xAB && byte(mbr, 0x5A) == 0x11 && byte(mbr, 450) == 0xEE &&
                    byte(mbr, 510) == 0x55,
                "the BPB area and the protective MBR partition table are kept");
        require(byte(first, 0x1F4) == 0x01 && byte(first, 0x1F5) == 0x08 && // LBA 2049
                    byte(first, 0x1FC) == 3 && byte(first, 0x1FD) == 0 &&   // 3 more sectors
                    byte(first, 0x1FE) == 0x20 && byte(first, 0x1FF) == 0x08 &&
                    byte(first, 512) == 0x22 && byte(first, 3 * 512 + 99) == 0x22 &&
                    byte(first, 3 * 512 + 100) == 0,
                "core.img is embedded with its block list");
        require(read_gpt(image).partitions.size() == 3, "GRUB embedding keeps the GPT intact");
        require(
            throws(
                [&]
                { install_grub_bios(image, payload / "boot.img", payload / "core.img", 2048, 3); }),
            "core.img larger than the BIOS boot partition is refused");
        require(throws(
                    [&]
                    {
                        install_grub_bios(image, payload / "core.img", payload / "core.img", 2048,
                                          2048);
                    }),
                "a wrong boot.img is refused");
    }

    // Independent cross-checks with util-linux when it is installed.
    if (!find_program("blkid", "/usr/sbin:/sbin:/usr/bin:/bin").empty())
    {
        const std::string probe = run("blkid -p -o export -O " + std::to_string(esp_offset) + " '" +
                                      image.string() + "'");
        require(probe.find("TYPE=vfat") != std::string::npos &&
                    probe.find("LABEL=ALFS-EFI") != std::string::npos &&
                    probe.find("VERSION=FAT32") != std::string::npos,
                "blkid recognizes the FAT32 volume:\n" + probe);
        const std::string table_probe = run("blkid -p -o export '" + image.string() + "'");
        require(table_probe.find("PTTYPE=gpt") != std::string::npos,
                "blkid recognizes the GPT:\n" + table_probe);
    }
    if (!find_program("partx", "/usr/sbin:/sbin:/usr/bin:/bin").empty())
    {
        const std::string listing =
            run("partx --show -o NR,START,END,TYPE '" + image.string() + "'");
        require(listing.find("c12a7328-f81f-11d2-ba4b-00a0c93ec93b") != std::string::npos &&
                    listing.find(std::to_string(esp_last)) != std::string::npos,
                "partx reads the partitions:\n" + listing);
    }

    fs::remove_all(root);
    std::cout << "Disk image test passed!\n";
    return 0;
}
