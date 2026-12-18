#include "alfs/runner/DiskImage.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "DiskImageDetail.hpp"

namespace alfs::runner
{
using namespace detail;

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
    /// @brief Number of data clusters; valid cluster numbers are 2 .. cluster_count + 1.
    std::uint64_t cluster_count = 0;

    /// @brief Opens the image and parses the FAT32 boot sector.
    /// @param image Image file.
    /// @param at Byte offset of the file system.
    /// @throws std::runtime_error If no FAT32 file system is there.
    FatReader(const std::filesystem::path &image, std::uint64_t at)
        : file(open_image(image, false))
        , offset(at)
    {
        std::array<std::uint8_t, 512> boot{};
        read_at(file, offset, boot.data(), boot.size());
        if (boot[510] != 0x55 || boot[511] != 0xAA || std::memcmp(&boot[82], "FAT32", 5) != 0)
            throw std::runtime_error("No FAT32 file system at offset " + std::to_string(at));
        bytes_per_sector = get16(&boot[11]);
        sectors_per_cluster = boot[13];
        const std::uint64_t reserved = get16(&boot[14]);
        const std::uint64_t fats = boot[16];
        const std::uint64_t fat_size = get32(&boot[36]);
        const std::uint64_t total_sectors =
            get16(&boot[19]) != 0 ? get16(&boot[19]) : get32(&boot[32]);
        if (bytes_per_sector < 512 || bytes_per_sector > 4096 || sectors_per_cluster == 0 ||
            fats == 0 || fat_size == 0)
            throw std::runtime_error("Corrupt FAT32 boot sector.");
        fat_start = reserved;
        data_start = reserved + fats * fat_size;
        if (total_sectors <= data_start)
            throw std::runtime_error("Corrupt FAT32 boot sector.");
        cluster_count = std::min<std::uint64_t>((total_sectors - data_start) / sectors_per_cluster,
                                                fat_size * bytes_per_sector / 4 - 2);
        root_cluster = get32(&boot[44]);
    }

    /// @brief Follows the FAT chain one step.
    /// @param cluster Current cluster.
    /// @return Next cluster (or an end-of-chain marker).
    /// @throws std::runtime_error On read errors.
    std::uint32_t next(std::uint32_t cluster) const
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
    std::string read_chain(std::uint32_t cluster, std::uint64_t limit) const
    {
        const std::uint64_t cluster_bytes = bytes_per_sector * sectors_per_cluster;
        std::string data;
        // A chain visits each cluster at most once: a loop in a corrupt FAT
        // would otherwise grow the result until memory runs out.
        std::vector<bool> visited(static_cast<std::size_t>(cluster_count + 2), false);
        while (cluster >= 2 && cluster < 0x0FFFFFF7U)
        {
            if (cluster >= cluster_count + 2 || visited[cluster])
                throw std::runtime_error("Corrupt FAT32 cluster chain at cluster " +
                                         std::to_string(cluster) + ".");
            visited[cluster] = true;
            std::string chunk(cluster_bytes, '\0');
            read_at(file,
                    offset +
                        (data_start + (cluster - 2ULL) * sectors_per_cluster) * bytes_per_sector,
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
    std::vector<Entry> list(std::uint32_t cluster) const
    {
        // FAT32 directories hold at most 65536 entries of 32 bytes.
        const std::string data = read_chain(cluster, 65536ULL * 32ULL);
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
                static constexpr std::array<int, 13> kOffsets = {1,  3,  5,  7,  9,  14, 16,
                                                                 18, 20, 22, 24, 28, 30};
                std::string part;
                for (const int slot : kOffsets)
                {
                    const std::uint16_t value = get16(entry + slot);
                    if (value == 0 || value == 0xFFFF)
                        break;
                    part.push_back(value < 0x80 ? static_cast<char>(value) : '?');
                }
                long_name.insert(0, part);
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
                item.info.name = ext.empty() ? base : std::format("{}.{}", base, ext);
            }
            long_name.clear();
            item.info.directory = (entry[11] & kAttrDirectory) != 0;
            item.info.size = get32(entry + 28);
            item.cluster =
                (static_cast<std::uint32_t>(get16(entry + 20)) << 16) | get16(entry + 26);
            entries.push_back(item);
        }
        return entries;
    }

    /// @brief Resolves a path case-insensitively from the root directory.
    /// @param path Slash-separated path ("" for the root).
    /// @return The entry.
    /// @throws std::runtime_error If a component is missing.
    Entry find(const std::string &path) const
    {
        Entry current;
        current.info.directory = true;
        current.cluster = root_cluster;
        for (const std::string &part : split_path(path))
        {
            if (!current.info.directory)
                throw std::runtime_error("Not a FAT directory: " + path);
            const std::vector<Entry> entries = list(current.cluster);
            const auto found = std::ranges::find_if(
                entries, [&](const Entry &entry) { return upper(entry.info.name) == upper(part); });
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
    const FatReader reader(image, offset_bytes);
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
    const FatReader reader(image, offset_bytes);
    const FatReader::Entry file = reader.find(path);
    if (file.info.directory)
        throw std::runtime_error("Not a FAT file: " + path);
    return file.info.size == 0 ? std::string() : reader.read_chain(file.cluster, file.info.size);
}

} // namespace alfs::runner
