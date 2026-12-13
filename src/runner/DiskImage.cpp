#include "alfs/runner/DiskImage.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Owns a file descriptor and closes it on destruction.
        struct File
        {
            int fd = -1;
            std::string path;
            ~File()
            {
                if (fd >= 0)
                    ::close(fd);
            }
        };

        /// @brief Opens an image file.
        /// @param image Image path.
        /// @param writable Open for reading and writing instead of read-only.
        /// @return The open file.
        /// @throws std::runtime_error If the file cannot be opened.
        File open_image(const std::filesystem::path &image, bool writable)
        {
            File file;
            file.path = image.string();
            file.fd = ::open(image.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
            if (file.fd < 0)
                throw std::runtime_error("Unable to open " + image.string() + ": " +
                                         std::strerror(errno));
            return file;
        }

        /// @brief Writes all bytes at an offset, retrying short writes.
        /// @param file Open file.
        /// @param offset Byte offset.
        /// @param data Bytes to write.
        /// @param size Number of bytes.
        /// @throws std::runtime_error If writing fails.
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
                                             std::strerror(errno));
                bytes += written;
                size -= static_cast<std::size_t>(written);
                offset += static_cast<std::uint64_t>(written);
            }
        }

        /// @brief Reads exactly @p size bytes at an offset.
        /// @param file Open file.
        /// @param offset Byte offset.
        /// @param data Destination buffer.
        /// @param size Number of bytes.
        /// @throws std::runtime_error On read errors or a premature end of file.
        void read_at(const File &file, std::uint64_t offset, void *data, std::size_t size)
        {
            auto *bytes = static_cast<std::uint8_t *>(data);
            while (size > 0)
            {
                const ssize_t count = ::pread(file.fd, bytes, size, static_cast<off_t>(offset));
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    throw std::runtime_error("Unable to read " + file.path +
                                             (count == 0 ? ": unexpected end of image"
                                                         : ": " + std::string(std::strerror(errno))));
                bytes += count;
                size -= static_cast<std::size_t>(count);
                offset += static_cast<std::uint64_t>(count);
            }
        }

        /// @brief Stores a little-endian 16-bit value.
        /// @param at Destination.
        /// @param value Value.
        /// @throws None.
        void put16(std::uint8_t *at, std::uint16_t value)
        {
            at[0] = static_cast<std::uint8_t>(value);
            at[1] = static_cast<std::uint8_t>(value >> 8);
        }

        /// @brief Stores a little-endian 32-bit value.
        /// @param at Destination.
        /// @param value Value.
        /// @throws None.
        void put32(std::uint8_t *at, std::uint32_t value)
        {
            for (int index = 0; index < 4; ++index)
                at[index] = static_cast<std::uint8_t>(value >> (8 * index));
        }

        /// @brief Stores a little-endian 64-bit value.
        /// @param at Destination.
        /// @param value Value.
        /// @throws None.
        void put64(std::uint8_t *at, std::uint64_t value)
        {
            for (int index = 0; index < 8; ++index)
                at[index] = static_cast<std::uint8_t>(value >> (8 * index));
        }

        /// @brief Loads a little-endian 16-bit value.
        /// @param at Source.
        /// @return Value.
        /// @throws None.
        std::uint16_t get16(const std::uint8_t *at)
        {
            return static_cast<std::uint16_t>(at[0] | (at[1] << 8));
        }

        /// @brief Loads a little-endian 32-bit value.
        /// @param at Source.
        /// @return Value.
        /// @throws None.
        std::uint32_t get32(const std::uint8_t *at)
        {
            return static_cast<std::uint32_t>(at[0]) | (static_cast<std::uint32_t>(at[1]) << 8) |
                   (static_cast<std::uint32_t>(at[2]) << 16) |
                   (static_cast<std::uint32_t>(at[3]) << 24);
        }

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
            kGptEntries * kGptEntrySize / kDiskSectorBytes;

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
                                             std::uint64_t first_usable,
                                             std::uint64_t last_usable,
                                             const std::array<std::uint8_t, 16> &disk_guid,
                                             std::uint64_t entries_lba,
                                             std::uint32_t entries_crc)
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
            if (!std::isxdigit(static_cast<unsigned char>(c)))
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

        std::vector<std::uint8_t> entries(kGptEntries * kGptEntrySize, 0);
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

        File file = open_image(image, true);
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
        put32(protective + 12, static_cast<std::uint32_t>(
                                   std::min<std::uint64_t>(total_sectors - 1, 0xFFFFFFFFULL)));
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
        write_at(file, 0, mbr.data(), mbr.size());

        const std::uint64_t backup_lba = total_sectors - 1;
        const std::uint64_t backup_entries = total_sectors - 1 - kGptEntrySectors;
        const auto primary = gpt_header(1, backup_lba, first_usable, last_usable, guid, 2,
                                        entries_crc);
        const auto backup = gpt_header(backup_lba, 1, first_usable, last_usable, guid,
                                       backup_entries, entries_crc);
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

    // ---------------------------------------------------------------- FAT32

    namespace
    {
        constexpr std::uint32_t kFatEnd = 0x0FFFFFFFU;
        constexpr std::uint32_t kFatReservedSectors = 32;
        constexpr std::uint8_t kAttrVolume = 0x08;
        constexpr std::uint8_t kAttrDirectory = 0x10;
        constexpr std::uint8_t kAttrArchive = 0x20;
        constexpr std::uint8_t kAttrLongName = 0x0F;

        /// @brief Tells whether @p c may appear in an 8.3 name.
        /// @param c Character.
        /// @return True for A-Z, 0-9, and the allowed punctuation.
        /// @throws None.
        bool is_short_name_char(char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   std::string_view("!#$%&'()-@^_`{}~").find(c) != std::string_view::npos;
        }

        /// @brief Rejects names FAT long names cannot hold (ASCII only here).
        /// @param name One path component.
        /// @throws std::runtime_error For empty, dot, too long, or invalid names.
        void validate_long_name(const std::string &name)
        {
            if (name.empty() || name.size() > 255 || name == "." || name == "..")
                throw std::runtime_error("Invalid FAT file name: '" + name + "'");
            for (const char c : name)
            {
                const auto value = static_cast<unsigned char>(c);
                if (value < 0x20 || value > 0x7E ||
                    std::string_view("\"*/:<>?\\|").find(c) != std::string_view::npos)
                    throw std::runtime_error("Unsupported character in FAT file name: '" + name + "'");
            }
        }

        /// @brief Converts @p name when it already is a plain upper-case 8.3 name.
        /// @param name One path component.
        /// @param short_name Receives the space-padded 11-byte name.
        /// @return True when no long-name entries are needed.
        /// @throws None.
        bool exact_short_name(const std::string &name, std::array<char, 11> &short_name)
        {
            const std::size_t dot = name.find('.');
            const std::string base = name.substr(0, dot);
            const std::string ext = dot == std::string::npos ? "" : name.substr(dot + 1);
            if (base.empty() || base.size() > 8 || ext.size() > 3 ||
                (dot != std::string::npos && ext.empty()) ||
                ext.find('.') != std::string::npos)
                return false;
            if (!std::all_of(base.begin(), base.end(), is_short_name_char) ||
                !std::all_of(ext.begin(), ext.end(), is_short_name_char))
                return false;
            short_name.fill(' ');
            std::copy(base.begin(), base.end(), short_name.begin());
            std::copy(ext.begin(), ext.end(), short_name.begin() + 8);
            return true;
        }

        /// @brief Generates a unique "BASE~N.EXT" alias for a long name.
        /// @param name Long name.
        /// @param used Short names already taken in the directory; updated.
        /// @return The 11-byte alias.
        /// @throws std::runtime_error If no unique alias is left.
        std::array<char, 11> alias_short_name(const std::string &name,
                                              std::set<std::string> &used)
        {
            const auto clean = [](std::string part)
            {
                std::string result;
                for (char c : part)
                {
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    if (c == ' ' || c == '.')
                        continue;
                    result.push_back(is_short_name_char(c) ? c : '_');
                }
                return result;
            };
            std::string trimmed = name;
            trimmed.erase(0, trimmed.find_first_not_of(". "));
            const std::size_t dot = trimmed.rfind('.');
            std::string base = clean(dot == std::string::npos || dot == 0 ? trimmed
                                                                         : trimmed.substr(0, dot));
            const std::string ext =
                dot == std::string::npos || dot == 0 ? "" : clean(trimmed.substr(dot + 1)).substr(0, 3);
            if (base.empty())
                base = "_";
            for (unsigned number = 1; number < 1000000; ++number)
            {
                const std::string tail = "~" + std::to_string(number);
                const std::string candidate_base = base.substr(0, 8 - tail.size()) + tail;
                std::array<char, 11> short_name{};
                short_name.fill(' ');
                std::copy(candidate_base.begin(), candidate_base.end(), short_name.begin());
                std::copy(ext.begin(), ext.end(), short_name.begin() + 8);
                const std::string key(short_name.begin(), short_name.end());
                if (used.insert(key).second)
                    return short_name;
            }
            throw std::runtime_error("Unable to generate a short name for " + name);
        }

        /// @brief Computes the 8.3 name checksum stored in long-name entries.
        /// @param short_name 11-byte name.
        /// @return Checksum.
        /// @throws None.
        std::uint8_t short_name_checksum(const std::array<char, 11> &short_name)
        {
            std::uint8_t sum = 0;
            for (const char c : short_name)
                sum = static_cast<std::uint8_t>(((sum & 1U) << 7) + (sum >> 1) +
                                                static_cast<std::uint8_t>(c));
            return sum;
        }

        /// @brief Converts a time to FAT date and time fields (UTC, from 1980).
        /// @param when Time to convert.
        /// @param date Receives the FAT date.
        /// @param time Receives the FAT time.
        /// @throws None.
        void dos_time(std::time_t when, std::uint16_t &date, std::uint16_t &time)
        {
            std::tm parts{};
            ::gmtime_r(&when, &parts);
            if (parts.tm_year < 80)
            {
                parts = std::tm{};
                parts.tm_year = 80;
                parts.tm_mday = 1;
            }
            date = static_cast<std::uint16_t>(((parts.tm_year - 80) << 9) | ((parts.tm_mon + 1) << 5) |
                                              parts.tm_mday);
            time = static_cast<std::uint16_t>((parts.tm_hour << 11) | (parts.tm_min << 5) |
                                              (parts.tm_sec / 2));
        }

        /// @brief Builds the directory entries of one name: long-name entries, then the 8.3 entry.
        /// @param name Long name.
        /// @param short_name 11-byte short name.
        /// @param long_name Emit long-name entries.
        /// @param attributes FAT attribute byte.
        /// @param cluster First cluster (0 for none).
        /// @param size File size in bytes.
        /// @param when Modification time.
        /// @return 32-byte entries in on-disk order.
        /// @throws None.
        std::vector<std::array<std::uint8_t, 32>> name_entries(
            const std::string &name, const std::array<char, 11> &short_name, bool long_name,
            std::uint8_t attributes, std::uint32_t cluster, std::uint32_t size, std::time_t when)
        {
            std::vector<std::array<std::uint8_t, 32>> entries;
            if (long_name)
            {
                const std::size_t count = (name.size() + 12) / 13;
                const std::uint8_t checksum = short_name_checksum(short_name);
                for (std::size_t order = count; order >= 1; --order)
                {
                    std::array<std::uint8_t, 32> entry{};
                    entry[0] = static_cast<std::uint8_t>(order | (order == count ? 0x40 : 0));
                    entry[11] = kAttrLongName;
                    entry[13] = checksum;
                    static constexpr std::array<int, 13> offsets = {1,  3,  5,  7,  9,  14, 16,
                                                                    18, 20, 22, 24, 28, 30};
                    for (std::size_t slot = 0; slot < 13; ++slot)
                    {
                        const std::size_t position = (order - 1) * 13 + slot;
                        std::uint16_t value = 0xFFFF;
                        if (position < name.size())
                            value = static_cast<unsigned char>(name[position]);
                        else if (position == name.size())
                            value = 0x0000;
                        put16(&entry[static_cast<std::size_t>(offsets[slot])], value);
                    }
                    entries.push_back(entry);
                }
            }
            std::array<std::uint8_t, 32> entry{};
            std::memcpy(entry.data(), short_name.data(), 11);
            entry[11] = attributes;
            std::uint16_t date = 0;
            std::uint16_t time = 0;
            dos_time(when, date, time);
            put16(&entry[14], time);
            put16(&entry[16], date);
            put16(&entry[18], date);
            put16(&entry[20], static_cast<std::uint16_t>(cluster >> 16));
            put16(&entry[22], time);
            put16(&entry[24], date);
            put16(&entry[26], static_cast<std::uint16_t>(cluster & 0xFFFF));
            put32(&entry[28], size);
            entries.push_back(entry);
            return entries;
        }

        /// @brief Splits "a/b/c" into components, ignoring empty ones.
        /// @param path Slash-separated path.
        /// @return Components.
        /// @throws None.
        std::vector<std::string> split_path(const std::string &path)
        {
            std::vector<std::string> parts;
            std::size_t start = 0;
            while (start <= path.size())
            {
                std::size_t end = path.find('/', start);
                if (end == std::string::npos)
                    end = path.size();
                if (end > start)
                    parts.push_back(path.substr(start, end - start));
                start = end + 1;
            }
            return parts;
        }

        /// @brief Upper-cases ASCII for case-insensitive comparisons.
        /// @param text Text.
        /// @return Upper-case copy.
        /// @throws None.
        std::string upper(std::string text)
        {
            for (char &c : text)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return text;
        }
    } // namespace

    /// @brief Finds or creates a directory node (case-insensitive, like FAT).
    /// @param path Slash-separated directory path.
    /// @return The node.
    /// @throws std::runtime_error For invalid names or a file in the way.
    FatImageBuilder::Node &FatImageBuilder::directory_node(const std::string &path)
    {
        Node *current = &root_;
        for (const std::string &part : split_path(path))
        {
            validate_long_name(part);
            auto existing = std::find_if(current->children.begin(), current->children.end(),
                                         [&](const Node &child)
                                         { return upper(child.name) == upper(part); });
            if (existing == current->children.end())
            {
                current->children.push_back(Node{part, true, {}, {}});
                current = &current->children.back();
            }
            else
            {
                if (!existing->directory)
                    throw std::runtime_error("FAT path component is a file: " + part);
                current = &*existing;
            }
        }
        return *current;
    }

    /// @brief Adds a directory and its parents.
    /// @param path Slash-separated directory path.
    /// @throws std::runtime_error For invalid names.
    void FatImageBuilder::add_directory(const std::string &path)
    {
        (void)directory_node(path);
    }

    /// @brief Adds (or replaces) a file copied from @p source at write time.
    /// @param path Slash-separated destination path.
    /// @param source Regular file on the host.
    /// @throws std::runtime_error For invalid names, non-regular or too large sources.
    void FatImageBuilder::add_file(const std::string &path, const std::filesystem::path &source)
    {
        std::vector<std::string> parts = split_path(path);
        if (parts.empty())
            throw std::runtime_error("Empty FAT file path.");
        const std::string name = parts.back();
        parts.pop_back();
        std::string parent;
        for (const std::string &part : parts)
            parent += part + "/";
        Node &directory = directory_node(parent);
        validate_long_name(name);
        std::error_code error;
        if (!std::filesystem::is_regular_file(source, error))
            throw std::runtime_error("Not a regular file: " + source.string());
        if (std::filesystem::file_size(source) > 0xFFFFFFFFULL)
            throw std::runtime_error("File too large for FAT: " + source.string());
        for (Node &child : directory.children)
        {
            if (upper(child.name) == upper(name))
            {
                if (child.directory)
                    throw std::runtime_error("FAT path is a directory: " + path);
                child.source = source;
                return;
            }
        }
        directory.children.push_back(Node{name, false, source, {}});
    }

    /// @brief Formats the FAT32 volume and writes all directories and files.
    /// @param image Existing image file.
    /// @param offset_bytes Partition start in bytes (also the hidden-sector count).
    /// @param size_bytes Volume size.
    /// @param label Volume label.
    /// @param volume_id Volume serial number.
    /// @throws std::runtime_error If the volume is too small, the content does not fit, or I/O fails.
    void FatImageBuilder::write(const std::filesystem::path &image, std::uint64_t offset_bytes,
                                std::uint64_t size_bytes, const std::string &label,
                                std::uint32_t volume_id) const
    {
        constexpr std::uint64_t sector = kDiskSectorBytes;
        const std::uint64_t total_sectors = size_bytes / sector;
        if (total_sectors > 0xFFFFFFFFULL)
            throw std::runtime_error("FAT32 volume too large.");
        const std::uint32_t sectors_per_cluster =
            size_bytes <= 260ULL * 1024 * 1024        ? 1
            : size_bytes <= 8ULL * 1024 * 1024 * 1024  ? 8
            : size_bytes <= 16ULL * 1024 * 1024 * 1024 ? 16
                                                       : 32;
        // Microsoft's FAT32 size formula (fatgen103).
        const std::uint64_t fat_divisor = (256ULL * sectors_per_cluster + 2) / 2;
        const std::uint64_t fat_sectors =
            (total_sectors - kFatReservedSectors + fat_divisor - 1) / fat_divisor;
        const std::uint64_t data_start = kFatReservedSectors + 2 * fat_sectors;
        if (total_sectors <= data_start)
            throw std::runtime_error("FAT32 volume too small.");
        const std::uint64_t cluster_count = (total_sectors - data_start) / sectors_per_cluster;
        if (cluster_count < 65525 || cluster_count > 0x0FFFFFF4ULL)
            throw std::runtime_error("A FAT32 volume needs at least 65525 clusters (about 33 MiB); "
                                     "this one has " + std::to_string(cluster_count) + ".");
        const std::uint64_t cluster_bytes = sector * sectors_per_cluster;

        // Short names and entry counts per directory, then contiguous clusters.
        struct Placed
        {
            const Node *node = nullptr;
            std::array<char, 11> short_name{};
            bool long_name = false;
            std::uint32_t cluster = 0;
            std::uint64_t clusters = 0;
            std::uint64_t size = 0;
            std::time_t when = 0;
            std::vector<std::size_t> children;
            std::size_t parent = 0;
        };
        std::vector<Placed> placed;
        placed.push_back(Placed{&root_, {}, false, 0, 0, 0, std::time(nullptr), {}, 0});
        for (std::size_t index = 0; index < placed.size(); ++index)
        {
            std::set<std::string> used;
            const Node *node = placed[index].node;
            std::vector<std::size_t> children;
            for (const Node &child : node->children)
            {
                Placed item;
                item.node = &child;
                item.parent = index;
                std::array<char, 11> exact{};
                if (exact_short_name(child.name, exact) &&
                    used.insert(std::string(exact.begin(), exact.end())).second)
                    item.short_name = exact;
                else
                {
                    item.short_name = alias_short_name(child.name, used);
                    item.long_name = true;
                }
                if (child.directory)
                    item.when = std::time(nullptr);
                else
                {
                    struct stat info
                    {
                    };
                    if (::stat(child.source.c_str(), &info) != 0)
                        throw std::runtime_error("Unable to read " + child.source.string());
                    item.size = static_cast<std::uint64_t>(info.st_size);
                    item.when = info.st_mtime;
                }
                children.push_back(placed.size());
                placed.push_back(item);
            }
            placed[index].children = std::move(children);
        }
        std::uint64_t next_cluster = 2;
        for (std::size_t index = 0; index < placed.size(); ++index)
        {
            Placed &item = placed[index];
            std::uint64_t bytes = item.size;
            if (item.node->directory)
            {
                std::uint64_t entries = index == 0 ? 1 : 2; // label, or "." and ".."
                for (const std::size_t child : item.children)
                    entries += 1 + (placed[child].long_name
                                        ? (placed[child].node->name.size() + 12) / 13
                                        : 0);
                bytes = std::max<std::uint64_t>(entries * 32, 1);
            }
            item.clusters = (bytes + cluster_bytes - 1) / cluster_bytes;
            if (item.clusters > 0)
            {
                item.cluster = static_cast<std::uint32_t>(next_cluster);
                next_cluster += item.clusters;
            }
        }
        if (next_cluster - 2 > cluster_count)
            throw std::runtime_error("The ESP content does not fit into " +
                                     std::to_string(size_bytes / (1024 * 1024)) + " MiB.");

        File file = open_image(image, true);
        const auto cluster_offset = [&](std::uint64_t cluster)
        { return offset_bytes + (data_start + (cluster - 2) * sectors_per_cluster) * sector; };

        // Boot sector, FSInfo, and their backups (sectors 6 and 7).
        std::vector<std::uint8_t> reserved(kFatReservedSectors * sector, 0);
        std::uint8_t *boot = reserved.data();
        boot[0] = 0xEB;
        boot[1] = 0x58;
        boot[2] = 0x90;
        std::memcpy(boot + 3, "ALFSNEXT", 8);
        put16(boot + 11, static_cast<std::uint16_t>(sector));
        boot[13] = static_cast<std::uint8_t>(sectors_per_cluster);
        put16(boot + 14, static_cast<std::uint16_t>(kFatReservedSectors));
        boot[16] = 2;
        boot[21] = 0xF8;
        put16(boot + 24, 63);
        put16(boot + 26, 255);
        put32(boot + 28, static_cast<std::uint32_t>(offset_bytes / sector));
        put32(boot + 32, static_cast<std::uint32_t>(total_sectors));
        put32(boot + 36, static_cast<std::uint32_t>(fat_sectors));
        put32(boot + 44, 2);
        put16(boot + 48, 1);
        put16(boot + 50, 6);
        boot[64] = 0x80;
        boot[66] = 0x29;
        put32(boot + 67, volume_id);
        std::string volume_label = upper(label).substr(0, 11);
        volume_label.resize(11, ' ');
        std::memcpy(boot + 71, volume_label.data(), 11);
        std::memcpy(boot + 82, "FAT32   ", 8);
        boot[510] = 0x55;
        boot[511] = 0xAA;
        std::uint8_t *info = reserved.data() + sector;
        put32(info, 0x41615252U);
        put32(info + 484, 0x61417272U);
        put32(info + 488, static_cast<std::uint32_t>(cluster_count - (next_cluster - 2)));
        put32(info + 492, static_cast<std::uint32_t>(next_cluster));
        put32(info + 508, 0xAA550000U);
        std::memcpy(reserved.data() + 6 * sector, reserved.data(), 2 * sector);
        write_at(file, offset_bytes, reserved.data(), reserved.size());

        // Both FATs, fully written so stale data in the image cannot survive.
        std::vector<std::uint8_t> fat(fat_sectors * sector, 0);
        put32(&fat[0], 0x0FFFFFF8U);
        put32(&fat[4], kFatEnd);
        for (const Placed &item : placed)
        {
            for (std::uint64_t step = 0; step < item.clusters; ++step)
            {
                const std::uint64_t cluster = item.cluster + step;
                put32(&fat[cluster * 4],
                      step + 1 == item.clusters ? kFatEnd : static_cast<std::uint32_t>(cluster + 1));
            }
        }
        for (std::uint64_t copy = 0; copy < 2; ++copy)
            write_at(file, offset_bytes + (kFatReservedSectors + copy * fat_sectors) * sector,
                     fat.data(), fat.size());

        // Directories and file data.
        for (std::size_t index = 0; index < placed.size(); ++index)
        {
            const Placed &item = placed[index];
            if (!item.node->directory)
            {
                if (item.size == 0)
                    continue;
                File source;
                source.path = item.node->source.string();
                source.fd = ::open(item.node->source.c_str(), O_RDONLY | O_CLOEXEC);
                if (source.fd < 0)
                    throw std::runtime_error("Unable to read " + source.path + ": " +
                                             std::strerror(errno));
                std::vector<std::uint8_t> buffer(1 << 20);
                std::uint64_t copied = 0;
                while (copied < item.size)
                {
                    const std::size_t chunk = static_cast<std::size_t>(
                        std::min<std::uint64_t>(buffer.size(), item.size - copied));
                    read_at(source, copied, buffer.data(), chunk);
                    write_at(file, cluster_offset(item.cluster) + copied, buffer.data(), chunk);
                    copied += chunk;
                }
                continue;
            }
            std::vector<std::uint8_t> data(item.clusters * cluster_bytes, 0);
            std::size_t position = 0;
            const auto append = [&](const std::array<std::uint8_t, 32> &entry)
            {
                std::memcpy(&data[position], entry.data(), 32);
                position += 32;
            };
            if (index == 0)
            {
                std::array<std::uint8_t, 32> entry{};
                std::memcpy(entry.data(), volume_label.data(), 11);
                entry[11] = kAttrVolume;
                std::uint16_t date = 0;
                std::uint16_t time = 0;
                dos_time(item.when, date, time);
                put16(&entry[22], time);
                put16(&entry[24], date);
                append(entry);
            }
            else
            {
                std::array<char, 11> dot{};
                dot.fill(' ');
                dot[0] = '.';
                append(name_entries(".", dot, false, kAttrDirectory, item.cluster, 0, item.when)[0]);
                dot[1] = '.';
                const std::uint32_t parent_cluster = item.parent == 0 ? 0 : placed[item.parent].cluster;
                append(name_entries("..", dot, false, kAttrDirectory, parent_cluster, 0, item.when)[0]);
            }
            for (const std::size_t child_index : item.children)
            {
                const Placed &child = placed[child_index];
                for (const auto &entry : name_entries(
                         child.node->name, child.short_name, child.long_name,
                         child.node->directory ? kAttrDirectory : kAttrArchive, child.cluster,
                         child.node->directory ? 0 : static_cast<std::uint32_t>(child.size),
                         child.when))
                    append(entry);
            }
            write_at(file, cluster_offset(item.cluster), data.data(), data.size());
        }
    }

    namespace
    {
        /// @brief Minimal FAT32 reader used to verify images.
        struct FatReader
        {
            File file;
            std::uint64_t offset = 0;
            std::uint64_t bytes_per_sector = 0;
            std::uint64_t sectors_per_cluster = 0;
            std::uint64_t fat_start = 0;
            std::uint64_t data_start = 0;
            std::uint32_t root_cluster = 0;

            /// @brief Opens the image and parses the FAT32 boot sector.
            /// @param image Image file.
            /// @param at Byte offset of the file system.
            /// @throws std::runtime_error If no FAT32 file system is there.
            FatReader(const std::filesystem::path &image, std::uint64_t at)
                : file(open_image(image, false)), offset(at)
            {
                std::array<std::uint8_t, 512> boot{};
                read_at(file, offset, boot.data(), boot.size());
                if (boot[510] != 0x55 || boot[511] != 0xAA ||
                    std::memcmp(&boot[82], "FAT32", 5) != 0)
                    throw std::runtime_error("No FAT32 file system at offset " + std::to_string(at));
                bytes_per_sector = get16(&boot[11]);
                sectors_per_cluster = boot[13];
                const std::uint64_t reserved = get16(&boot[14]);
                const std::uint64_t fats = boot[16];
                const std::uint64_t fat_size = get32(&boot[36]);
                if (bytes_per_sector == 0 || sectors_per_cluster == 0 || fats == 0)
                    throw std::runtime_error("Corrupt FAT32 boot sector.");
                fat_start = reserved;
                data_start = reserved + fats * fat_size;
                root_cluster = get32(&boot[44]);
            }

            /// @brief Follows the FAT chain one step.
            /// @param cluster Current cluster.
            /// @return Next cluster (or an end-of-chain marker).
            /// @throws std::runtime_error On read errors.
            std::uint32_t next(std::uint32_t cluster)
            {
                std::array<std::uint8_t, 4> value{};
                read_at(file, offset + fat_start * bytes_per_sector + cluster * 4ULL, value.data(), 4);
                return get32(value.data()) & 0x0FFFFFFFU;
            }

            /// @brief Reads a cluster chain.
            /// @param cluster First cluster.
            /// @param limit Maximum number of bytes to return.
            /// @return The data, truncated to @p limit.
            /// @throws std::runtime_error On read errors.
            std::string read_chain(std::uint32_t cluster, std::uint64_t limit)
            {
                const std::uint64_t cluster_bytes = bytes_per_sector * sectors_per_cluster;
                std::string data;
                for (std::size_t guard = 0; cluster >= 2 && cluster < 0x0FFFFFF7U && guard < (1U << 24);
                     ++guard)
                {
                    std::string chunk(cluster_bytes, '\0');
                    read_at(file,
                            offset + (data_start + (cluster - 2ULL) * sectors_per_cluster) * bytes_per_sector,
                            chunk.data(), chunk.size());
                    data += chunk;
                    if (data.size() >= limit)
                        break;
                    cluster = next(cluster);
                }
                if (data.size() > limit)
                    data.resize(limit);
                return data;
            }

            /// @brief A parsed directory entry with its first cluster.
            struct Entry
            {
                FatDirectoryEntry info;
                std::uint32_t cluster = 0;
            };

            /// @brief Lists a directory, joining long names and skipping ".", "..", and labels.
            /// @param cluster First cluster of the directory.
            /// @return Entries.
            /// @throws std::runtime_error On read errors.
            std::vector<Entry> list(std::uint32_t cluster)
            {
                const std::string data = read_chain(cluster, UINT64_MAX >> 1);
                std::vector<Entry> entries;
                std::string long_name;
                for (std::size_t position = 0; position + 32 <= data.size(); position += 32)
                {
                    const auto *entry = reinterpret_cast<const std::uint8_t *>(&data[position]);
                    if (entry[0] == 0x00)
                        break;
                    if (entry[0] == 0xE5)
                    {
                        long_name.clear();
                        continue;
                    }
                    if (entry[11] == kAttrLongName)
                    {
                        static constexpr std::array<int, 13> offsets = {1,  3,  5,  7,  9,  14, 16,
                                                                        18, 20, 22, 24, 28, 30};
                        std::string part;
                        for (const int slot : offsets)
                        {
                            const std::uint16_t value = get16(entry + slot);
                            if (value == 0 || value == 0xFFFF)
                                break;
                            part.push_back(value < 0x80 ? static_cast<char>(value) : '?');
                        }
                        long_name = part + long_name;
                        continue;
                    }
                    if ((entry[11] & kAttrVolume) != 0 || entry[0] == '.')
                    {
                        long_name.clear();
                        continue;
                    }
                    Entry item;
                    if (!long_name.empty())
                        item.info.name = long_name;
                    else
                    {
                        std::string base(reinterpret_cast<const char *>(entry), 8);
                        std::string ext(reinterpret_cast<const char *>(entry + 8), 3);
                        base.erase(base.find_last_not_of(' ') + 1);
                        ext.erase(ext.find_last_not_of(' ') + 1);
                        item.info.name = ext.empty() ? base : base + "." + ext;
                    }
                    long_name.clear();
                    item.info.directory = (entry[11] & kAttrDirectory) != 0;
                    item.info.size = get32(entry + 28);
                    item.cluster = (static_cast<std::uint32_t>(get16(entry + 20)) << 16) |
                                   get16(entry + 26);
                    entries.push_back(item);
                }
                return entries;
            }

            /// @brief Resolves a path case-insensitively from the root directory.
            /// @param path Slash-separated path ("" for the root).
            /// @return The entry.
            /// @throws std::runtime_error If a component is missing.
            Entry find(const std::string &path)
            {
                Entry current;
                current.info.directory = true;
                current.cluster = root_cluster;
                for (const std::string &part : split_path(path))
                {
                    if (!current.info.directory)
                        throw std::runtime_error("Not a FAT directory: " + path);
                    const std::vector<Entry> entries = list(current.cluster);
                    const auto found = std::find_if(entries.begin(), entries.end(),
                                                    [&](const Entry &entry)
                                                    { return upper(entry.info.name) == upper(part); });
                    if (found == entries.end())
                        throw std::runtime_error("No such FAT path: " + path);
                    current = *found;
                }
                return current;
            }
        };
    } // namespace

    /// @brief Lists a directory of a FAT32 volume inside an image.
    /// @param image Image file.
    /// @param offset_bytes File system offset.
    /// @param path Directory path ("" for the root).
    /// @return Entries without ".", "..", and the volume label.
    /// @throws std::runtime_error If the path is missing or not a directory.
    std::vector<FatDirectoryEntry> list_fat_directory(const std::filesystem::path &image,
                                                      std::uint64_t offset_bytes,
                                                      const std::string &path)
    {
        FatReader reader(image, offset_bytes);
        const FatReader::Entry directory = reader.find(path);
        if (!directory.info.directory)
            throw std::runtime_error("Not a FAT directory: " + path);
        std::vector<FatDirectoryEntry> result;
        for (const FatReader::Entry &entry : reader.list(directory.cluster))
            result.push_back(entry.info);
        return result;
    }

    /// @brief Reads a file of a FAT32 volume inside an image.
    /// @param image Image file.
    /// @param offset_bytes File system offset.
    /// @param path File path.
    /// @return File contents.
    /// @throws std::runtime_error If the path is missing or a directory.
    std::string read_fat_file(const std::filesystem::path &image, std::uint64_t offset_bytes,
                              const std::string &path)
    {
        FatReader reader(image, offset_bytes);
        const FatReader::Entry file = reader.find(path);
        if (file.info.directory)
            throw std::runtime_error("Not a FAT file: " + path);
        return file.info.size == 0 ? std::string() : reader.read_chain(file.cluster, file.info.size);
    }

    /// @brief Embeds GRUB boot.img and core.img like grub-bios-setup, without device probing.
    /// @param image Image file with a GPT.
    /// @param boot_img GRUB boot.img.
    /// @param core_img GRUB core.img.
    /// @param embed_lba First sector of the BIOS boot partition.
    /// @param embed_sectors Sectors in the BIOS boot partition.
    /// @throws std::runtime_error If an input is invalid or core.img does not fit.
    void install_grub_bios(const std::filesystem::path &image,
                           const std::filesystem::path &boot_img,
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
            File file = open_image(path, false);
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
        if (core.size() < 2 * kDiskSectorBytes ||
            get16(&core[kDiskSectorBytes - 2]) != kCoreSegment)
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

        File file = open_image(image, true);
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
