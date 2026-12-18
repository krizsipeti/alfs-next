#include "alfs/runner/DiskImage.hpp"

#include "alfs/core/ErrnoText.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "DiskImageDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace detail
{
File open_image(const std::filesystem::path &image, bool writable)
{
    File file;
    file.path = image.string();
    file.fd = ::open(image.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (file.fd < 0)
        throw std::runtime_error("Unable to open " + image.string() + ": " +
                                 core::errno_text(errno));
    return file;
}

void write_at(const File &file, std::uint64_t offset, const void *data, std::size_t size)
{
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    while (size > 0)
    {
        const ssize_t written = ::pwrite(file.fd, bytes, size, static_cast<off_t>(offset));
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            throw std::runtime_error("Unable to write " + file.path + ": " +
                                     core::errno_text(errno));
        bytes += written;
        size -= static_cast<std::size_t>(written);
        offset += static_cast<std::uint64_t>(written);
    }
}

void read_at(const File &file, std::uint64_t offset, void *data, std::size_t size)
{
    auto *bytes = static_cast<std::uint8_t *>(data);
    while (size > 0)
    {
        const ssize_t count = ::pread(file.fd, bytes, size, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            throw std::runtime_error(
                "Unable to read " + file.path +
                (count == 0 ? ": unexpected end of image" : ": " + core::errno_text(errno)));
        bytes += count;
        size -= static_cast<std::size_t>(count);
        offset += static_cast<std::uint64_t>(count);
    }
}

void put16(std::uint8_t *at, std::uint16_t value)
{
    at[0] = static_cast<std::uint8_t>(value);
    at[1] = static_cast<std::uint8_t>(value >> 8);
}

void put32(std::uint8_t *at, std::uint32_t value)
{
    for (int index = 0; index < 4; ++index)
        at[index] = static_cast<std::uint8_t>(value >> (8 * index));
}
} // namespace detail

namespace
{
/// @brief Stores a little-endian 64-bit value.
/// @param at Destination.
/// @param value Value.
/// @throws None.
void put64(std::uint8_t *at, std::uint64_t value)
{
    for (int index = 0; index < 8; ++index)
        at[index] = static_cast<std::uint8_t>(value >> (8 * index));
}
} // namespace

namespace detail
{
std::uint16_t get16(const std::uint8_t *at)
{
    return static_cast<std::uint16_t>(at[0] | (at[1] << 8));
}

std::uint32_t get32(const std::uint8_t *at)
{
    return static_cast<std::uint32_t>(at[0]) | (static_cast<std::uint32_t>(at[1]) << 8) |
           (static_cast<std::uint32_t>(at[2]) << 16) | (static_cast<std::uint32_t>(at[3]) << 24);
}
} // namespace detail

namespace
{
/// @brief Loads a little-endian 64-bit value.
/// @param at Source.
/// @return Value.
/// @throws None.
std::uint64_t get64(const std::uint8_t *at)
{
    return static_cast<std::uint64_t>(get32(at)) |
           (static_cast<std::uint64_t>(get32(at + 4)) << 32);
}

constexpr std::uint32_t kGptEntries = 128;

constexpr std::uint32_t kGptEntrySize = 128;

constexpr std::uint64_t kGptEntrySectors =
    std::uint64_t{kGptEntries} * kGptEntrySize / kDiskSectorBytes;

/// @brief Builds a GPT header sector with its CRC.
/// @param current LBA of this header.
/// @param backup LBA of the other header.
/// @param first_usable First usable LBA.
/// @param last_usable Last usable LBA.
/// @param disk_guid Disk GUID bytes.
/// @param entries_lba First LBA of the partition entry array.
/// @param entries_crc CRC-32 of the partition entry array.
/// @return One 512-byte sector.
/// @throws None.
std::vector<std::uint8_t> gpt_header(std::uint64_t current, std::uint64_t backup,
                                     std::uint64_t first_usable, std::uint64_t last_usable,
                                     const std::array<std::uint8_t, 16> &disk_guid,
                                     std::uint64_t entries_lba, std::uint32_t entries_crc)
{
    std::vector<std::uint8_t> sector(kDiskSectorBytes, 0);
    std::memcpy(sector.data(), "EFI PART", 8);
    put32(&sector[8], 0x00010000U);
    put32(&sector[12], 92);
    put64(&sector[24], current);
    put64(&sector[32], backup);
    put64(&sector[40], first_usable);
    put64(&sector[48], last_usable);
    std::memcpy(&sector[56], disk_guid.data(), 16);
    put64(&sector[72], entries_lba);
    put32(&sector[80], kGptEntries);
    put32(&sector[84], kGptEntrySize);
    put32(&sector[88], entries_crc);
    put32(&sector[16], crc32_ieee(sector.data(), 92));
    return sector;
}
} // namespace

/// @brief CRC-32 (IEEE 802.3) with a lazily built table.
/// @param data Bytes to checksum.
/// @param size Number of bytes.
/// @param crc Running value (0 to start).
/// @return Updated CRC.
/// @throws None.
std::uint32_t crc32_ieee(const void *data, std::size_t size, std::uint32_t crc)
{
    static const auto table = []
    {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t index = 0; index < 256; ++index)
        {
            std::uint32_t value = index;
            for (int bit = 0; bit < 8; ++bit)
                value = (value & 1U) != 0 ? 0xEDB88320U ^ (value >> 1) : value >> 1;
            values[index] = value;
        }
        return values;
    }();
    crc = ~crc;
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t index = 0; index < size; ++index)
        crc = table[(crc ^ bytes[index]) & 0xFFU] ^ (crc >> 8);
    return ~crc;
}

/// @brief Parses GUID text into mixed-endian GPT byte order.
/// @param text GUID text.
/// @return 16 bytes.
/// @throws std::runtime_error If @p text is not a GUID.
std::array<std::uint8_t, 16> guid_to_bytes(std::string_view text)
{
    std::string hex;
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        const char c = text[index];
        if (c == '-')
        {
            if (index != 8 && index != 13 && index != 18 && index != 23)
                throw std::runtime_error("Invalid GUID: " + std::string(text));
            continue;
        }
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0)
            throw std::runtime_error("Invalid GUID: " + std::string(text));
        hex.push_back(c);
    }
    if (hex.size() != 32 || text.size() != 36)
        throw std::runtime_error("Invalid GUID: " + std::string(text));
    std::array<std::uint8_t, 16> raw{};
    for (std::size_t index = 0; index < 16; ++index)
        raw[index] = static_cast<std::uint8_t>(std::stoul(hex.substr(index * 2, 2), nullptr, 16));
    std::array<std::uint8_t, 16> bytes = raw;
    // time_low, time_mid, and time_hi_and_version are little-endian on disk.
    for (int index = 0; index < 4; ++index)
        bytes[index] = raw[3 - index];
    bytes[4] = raw[5];
    bytes[5] = raw[4];
    bytes[6] = raw[7];
    bytes[7] = raw[6];
    return bytes;
}

/// @brief Formats GPT-ordered GUID bytes as upper-case text.
/// @param bytes GUID bytes.
/// @return GUID text.
/// @throws None.
std::string guid_to_string(const std::array<std::uint8_t, 16> &bytes)
{
    const std::array<int, 16> order = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    static const char *digits = "0123456789ABCDEF";
    std::string text;
    for (std::size_t index = 0; index < 16; ++index)
    {
        if (index == 4 || index == 6 || index == 8 || index == 10)
            text.push_back('-');
        const std::uint8_t value = bytes[static_cast<std::size_t>(order[index])];
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 0x0F]);
    }
    return text;
}

/// @brief Writes the protective MBR and both GPT copies, keeping MBR boot code.
/// @param image Existing image file.
/// @param total_sectors Disk size in sectors.
/// @param disk_guid Disk GUID.
/// @param partitions Partitions in table order.
/// @throws std::runtime_error For invalid or overlapping layouts and write errors.
void write_gpt(const std::filesystem::path &image, std::uint64_t total_sectors,
               const std::string &disk_guid, const std::vector<GptPartition> &partitions)
{
    const std::uint64_t first_usable = 2 + kGptEntrySectors;
    if (total_sectors < 2 * first_usable + 1)
        throw std::runtime_error("Disk image is too small for a GPT.");
    const std::uint64_t last_usable = total_sectors - 2 - kGptEntrySectors;
    if (partitions.size() > kGptEntries)
        throw std::runtime_error("Too many GPT partitions.");

    std::vector<std::uint8_t> entries(std::size_t{kGptEntries} * kGptEntrySize, 0);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    for (std::size_t index = 0; index < partitions.size(); ++index)
    {
        const GptPartition &partition = partitions[index];
        if (partition.first_lba < first_usable || partition.last_lba > last_usable ||
            partition.first_lba > partition.last_lba)
            throw std::runtime_error("GPT partition " + std::to_string(index + 1) +
                                     " lies outside the usable sectors.");
        for (const auto &[first, last] : ranges)
        {
            if (partition.first_lba <= last && first <= partition.last_lba)
                throw std::runtime_error("GPT partitions overlap.");
        }
        ranges.emplace_back(partition.first_lba, partition.last_lba);
        if (partition.name.size() > 36)
            throw std::runtime_error("GPT partition name too long: " + partition.name);
        std::uint8_t *entry = &entries[index * kGptEntrySize];
        const auto type = guid_to_bytes(partition.type_guid);
        const auto unique = guid_to_bytes(partition.unique_guid);
        std::memcpy(entry, type.data(), 16);
        std::memcpy(entry + 16, unique.data(), 16);
        put64(entry + 32, partition.first_lba);
        put64(entry + 40, partition.last_lba);
        put64(entry + 48, partition.attributes);
        for (std::size_t character = 0; character < partition.name.size(); ++character)
        {
            const auto value = static_cast<unsigned char>(partition.name[character]);
            if (value < 0x20 || value > 0x7E)
                throw std::runtime_error("GPT partition names must be printable ASCII.");
            put16(entry + 56 + 2 * character, value);
        }
    }
    const std::uint32_t entries_crc = crc32_ieee(entries.data(), entries.size());
    const auto guid = guid_to_bytes(disk_guid);

    const File file = open_image(image, true);
    // Protective MBR: keep the boot code area (first 440 bytes).
    std::vector<std::uint8_t> mbr(kDiskSectorBytes, 0);
    read_at(file, 0, mbr.data(), mbr.size());
    std::fill(mbr.begin() + 446, mbr.end(), 0);
    std::uint8_t *protective = &mbr[446];
    protective[1] = 0x00;
    protective[2] = 0x02;
    protective[3] = 0x00;
    protective[4] = 0xEE;
    protective[5] = 0xFF;
    protective[6] = 0xFF;
    protective[7] = 0xFF;
    put32(protective + 8, 1);
    put32(protective + 12,
          static_cast<std::uint32_t>(std::min<std::uint64_t>(total_sectors - 1, 0xFFFFFFFFULL)));
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    write_at(file, 0, mbr.data(), mbr.size());

    const std::uint64_t backup_lba = total_sectors - 1;
    const std::uint64_t backup_entries = total_sectors - 1 - kGptEntrySectors;
    const auto primary = gpt_header(1, backup_lba, first_usable, last_usable, guid, 2, entries_crc);
    const auto backup =
        gpt_header(backup_lba, 1, first_usable, last_usable, guid, backup_entries, entries_crc);
    write_at(file, kDiskSectorBytes, primary.data(), primary.size());
    write_at(file, 2 * kDiskSectorBytes, entries.data(), entries.size());
    write_at(file, backup_entries * kDiskSectorBytes, entries.data(), entries.size());
    write_at(file, backup_lba * kDiskSectorBytes, backup.data(), backup.size());
}

/// @brief Reads the GPT and checks signatures, CRCs, and the backup copy.
/// @param image Image file.
/// @return The table.
/// @throws std::runtime_error If the GPT is missing or inconsistent.
GptTable read_gpt(const std::filesystem::path &image)
{
    File file = open_image(image, false);
    const auto read_header = [&](std::uint64_t lba)
    {
        std::vector<std::uint8_t> sector(kDiskSectorBytes);
        read_at(file, lba * kDiskSectorBytes, sector.data(), sector.size());
        if (std::memcmp(sector.data(), "EFI PART", 8) != 0 || get32(&sector[12]) != 92)
            throw std::runtime_error("No GPT header at sector " + std::to_string(lba));
        const std::uint32_t stored = get32(&sector[16]);
        put32(&sector[16], 0);
        if (crc32_ieee(sector.data(), 92) != stored)
            throw std::runtime_error("GPT header CRC mismatch at sector " + std::to_string(lba));
        put32(&sector[16], stored);
        return sector;
    };
    const auto read_entries = [&](const std::vector<std::uint8_t> &header)
    {
        const std::uint32_t count = get32(&header[80]);
        const std::uint32_t size = get32(&header[84]);
        if (count == 0 || count > 1024 || size < 128 || size > 1024)
            throw std::runtime_error("Unsupported GPT entry layout.");
        std::vector<std::uint8_t> entries(static_cast<std::size_t>(count) * size);
        read_at(file, get64(&header[72]) * kDiskSectorBytes, entries.data(), entries.size());
        if (crc32_ieee(entries.data(), entries.size()) != get32(&header[88]))
            throw std::runtime_error("GPT partition entry CRC mismatch.");
        return entries;
    };
    std::vector<std::uint8_t> mbr(kDiskSectorBytes);
    read_at(file, 0, mbr.data(), mbr.size());
    if (mbr[510] != 0x55 || mbr[511] != 0xAA || mbr[446 + 4] != 0xEE)
        throw std::runtime_error("Missing protective MBR.");
    const auto primary = read_header(1);
    const auto entries = read_entries(primary);
    const auto backup = read_header(get64(&primary[32]));
    if (get64(&backup[32]) != 1 || read_entries(backup) != entries ||
        std::memcmp(&backup[56], &primary[56], 16) != 0)
        throw std::runtime_error("The backup GPT does not match the primary one.");

    GptTable table;
    std::array<std::uint8_t, 16> guid{};
    std::memcpy(guid.data(), &primary[56], 16);
    table.disk_guid = guid_to_string(guid);
    table.first_usable_lba = get64(&primary[40]);
    table.last_usable_lba = get64(&primary[48]);
    const std::uint32_t size = get32(&primary[84]);
    for (std::size_t offset = 0; offset < entries.size(); offset += size)
    {
        const std::uint8_t *entry = &entries[offset];
        if (std::all_of(entry, entry + 16, [](std::uint8_t value) { return value == 0; }))
            continue;
        GptPartition partition;
        std::memcpy(guid.data(), entry, 16);
        partition.type_guid = guid_to_string(guid);
        std::memcpy(guid.data(), entry + 16, 16);
        partition.unique_guid = guid_to_string(guid);
        partition.first_lba = get64(entry + 32);
        partition.last_lba = get64(entry + 40);
        partition.attributes = get64(entry + 48);
        for (std::size_t character = 0; character < 36; ++character)
        {
            const std::uint16_t value = get16(entry + 56 + 2 * character);
            if (value == 0)
                break;
            partition.name.push_back(value < 0x80 ? static_cast<char>(value) : '?');
        }
        table.partitions.push_back(std::move(partition));
    }
    return table;
}

/// @brief Embeds GRUB boot.img and core.img like grub-bios-setup, without device probing.
/// @param image Image file with a GPT.
/// @param boot_img GRUB boot.img.
/// @param core_img GRUB core.img.
/// @param embed_lba First sector of the BIOS boot partition.
/// @param embed_sectors Sectors in the BIOS boot partition.
/// @throws std::runtime_error If an input is invalid or core.img does not fit.
void install_grub_bios(const std::filesystem::path &image, const std::filesystem::path &boot_img,
                       const std::filesystem::path &core_img, std::uint64_t embed_lba,
                       std::uint64_t embed_sectors)
{
    // Offsets from GRUB's include/grub/i386/pc/boot.h.
    constexpr std::size_t kBpbStart = 0x03;
    constexpr std::size_t kBpbEnd = 0x5A;
    constexpr std::size_t kKernelSector = 0x5C;
    constexpr std::size_t kDriveCheck = 0x66;
    constexpr std::size_t kWindowsNtMagic = 0x1B8;
    constexpr std::size_t kBlockListSize = 12;
    constexpr std::uint16_t kCoreSegment = 0x820; // GRUB_BOOT_I386_PC_KERNEL_SEG + 0x20

    const auto read_all = [](const std::filesystem::path &path)
    {
        std::error_code error;
        const auto size = std::filesystem::file_size(path, error);
        if (error || size > 64ULL * 1024 * 1024)
            throw std::runtime_error("Unable to read " + path.string());
        const File file = open_image(path, false);
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        if (!data.empty())
            read_at(file, 0, data.data(), data.size());
        return data;
    };
    std::vector<std::uint8_t> boot = read_all(boot_img);
    std::vector<std::uint8_t> core = read_all(core_img);
    if (boot.size() != kDiskSectorBytes || boot[510] != 0x55 || boot[511] != 0xAA ||
        boot[kDriveCheck] != 0xEB)
        throw std::runtime_error(boot_img.string() + " is not a GRUB i386-pc boot.img.");
    if (core.size() < 2 * kDiskSectorBytes || get16(&core[kDiskSectorBytes - 2]) != kCoreSegment)
        throw std::runtime_error(core_img.string() + " is not a GRUB i386-pc core.img.");
    const std::uint64_t core_sectors = (core.size() + kDiskSectorBytes - 1) / kDiskSectorBytes;
    if (core_sectors > embed_sectors || core_sectors - 1 > 0xFFFF)
        throw std::runtime_error("core.img (" + std::to_string(core.size()) +
                                 " bytes) does not fit into the BIOS boot partition.");
    core.resize(core_sectors * kDiskSectorBytes, 0);

    // One contiguous block list entry: the sectors after the first one.
    std::uint8_t *block = &core[kDiskSectorBytes - kBlockListSize];
    put64(block, embed_lba + 1);
    put16(block + 8, static_cast<std::uint16_t>(core_sectors - 1));
    put16(block + 10, kCoreSegment);
    // diskboot.img stops at the next (lower) entry, whose length must be zero.
    if (get16(block - kBlockListSize + 8) != 0)
        throw std::runtime_error(core_img.string() + " has an unexpected block list layout.");

    const File file = open_image(image, true);
    std::vector<std::uint8_t> mbr(kDiskSectorBytes);
    read_at(file, 0, mbr.data(), mbr.size());
    std::copy(mbr.begin() + kBpbStart, mbr.begin() + kBpbEnd, boot.begin() + kBpbStart);
    std::copy(mbr.begin() + kWindowsNtMagic, mbr.end(), boot.begin() + kWindowsNtMagic);
    put64(&boot[kKernelSector], embed_lba);
    boot[kDriveCheck] = 0x90; // hard disk: skip the buggy-BIOS drive check jump
    boot[kDriveCheck + 1] = 0x90;
    write_at(file, embed_lba * kDiskSectorBytes, core.data(), core.size());
    write_at(file, 0, boot.data(), boot.size());
}
} // namespace alfs::runner
