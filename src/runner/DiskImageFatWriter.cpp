#include "alfs/core/ErrnoText.hpp"
#include "alfs/runner/DiskImage.hpp"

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

namespace
{
constexpr std::uint32_t kFatEnd = 0x0FFFFFFFU;

constexpr std::uint32_t kFatReservedSectors = 32;

constexpr std::uint8_t kAttrArchive = 0x20;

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
        (dot != std::string::npos && ext.empty()) || ext.find('.') != std::string::npos)
        return false;
    if (!std::ranges::all_of(base, is_short_name_char) ||
        !std::ranges::all_of(ext, is_short_name_char))
        return false;
    short_name.fill(' ');
    std::ranges::copy(base, short_name.begin());
    std::ranges::copy(ext, short_name.begin() + 8);
    return true;
}

/// @brief Generates a unique "BASE~N.EXT" alias for a long name.
/// @param name Long name.
/// @param used Short names already taken in the directory; updated.
/// @return The 11-byte alias.
/// @throws std::runtime_error If no unique alias is left.
std::array<char, 11> alias_short_name(const std::string &name, std::set<std::string> &used)
{
    const auto clean = [](const std::string &part)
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
    std::string base =
        clean(dot == std::string::npos || dot == 0 ? trimmed : trimmed.substr(0, dot));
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
        std::ranges::copy(candidate_base, short_name.begin());
        std::ranges::copy(ext, short_name.begin() + 8);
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
std::vector<std::array<std::uint8_t, 32>>
name_entries(const std::string &name, const std::array<char, 11> &short_name, bool long_name,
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
            static constexpr std::array<int, 13> kOffsets = {1,  3,  5,  7,  9,  14, 16,
                                                             18, 20, 22, 24, 28, 30};
            for (std::size_t slot = 0; slot < 13; ++slot)
            {
                const std::size_t position = (order - 1) * 13 + slot;
                std::uint16_t value = 0xFFFF;
                if (position < name.size())
                    value = static_cast<unsigned char>(name[position]);
                else if (position == name.size())
                    value = 0x0000;
                put16(&entry[static_cast<std::size_t>(kOffsets[slot])], value);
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

/// @brief Bytes of one sector of the volume.
constexpr std::uint64_t kSector = kDiskSectorBytes;

/// @brief Sector and cluster counts of a FAT32 volume.
struct FatGeometry
{
    /// @brief Sectors of the volume.
    std::uint64_t total_sectors = 0;
    /// @brief Sectors of one cluster.
    std::uint32_t sectors_per_cluster = 0;
    /// @brief Sectors of one FAT.
    std::uint64_t fat_sectors = 0;
    /// @brief First sector of the data area, relative to the volume.
    std::uint64_t data_start = 0;
    /// @brief Clusters of the data area.
    std::uint64_t cluster_count = 0;
    /// @brief Bytes of one cluster.
    std::uint64_t cluster_bytes = 0;
};

/// @brief Computes the geometry of a FAT32 volume with Microsoft's cluster sizes.
/// @param size_bytes Volume size.
/// @return Sector and cluster counts.
/// @throws std::runtime_error If the volume is too large or has too few clusters for FAT32.
[[nodiscard]] FatGeometry fat_geometry(std::uint64_t size_bytes)
{
    const std::uint64_t total_sectors = size_bytes / kSector;
    if (total_sectors > 0xFFFFFFFFULL)
        throw std::runtime_error("FAT32 volume too large.");
    const std::uint32_t sectors_per_cluster = size_bytes <= 260ULL * 1024 * 1024         ? 1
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
                                 "this one has " +
                                 std::to_string(cluster_count) + ".");
    const std::uint64_t cluster_bytes = kSector * sectors_per_cluster;
    return FatGeometry{.total_sectors = total_sectors,
                       .sectors_per_cluster = sectors_per_cluster,
                       .fat_sectors = fat_sectors,
                       .data_start = data_start,
                       .cluster_count = cluster_count,
                       .cluster_bytes = cluster_bytes};
}
} // namespace

namespace detail
{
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

std::string upper(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}
} // namespace detail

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
        auto existing = std::ranges::find_if(current->children, [&](const Node &child)
                                             { return upper(child.name) == upper(part); });
        if (existing == current->children.end())
        {
            current->children.push_back(
                Node{.name = part, .directory = true, .source = {}, .children = {}});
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
    directory.children.push_back(
        Node{.name = name, .directory = false, .source = source, .children = {}});
}

/// @brief One write() call: where each node goes, and the phases writing the volume.
class FatImageBuilder::VolumeWrite
{
public:
    /// @brief Computes the geometry of the volume.
    /// @param root Root directory of the builder; must outlive the write.
    /// @param offset_bytes Partition start in bytes (also the hidden-sector count).
    /// @param size_bytes Volume size.
    /// @throws std::runtime_error If the volume is too large or has too few clusters for FAT32.
    VolumeWrite(const Node &root, std::uint64_t offset_bytes, std::uint64_t size_bytes);

    /// @brief Places every node, then formats the volume and writes all directories and files.
    /// @param image Existing image file.
    /// @param label Volume label.
    /// @param volume_id Volume serial number.
    /// @throws std::runtime_error If a source cannot be read, the content does not fit, or I/O
    ///         fails.
    void run(const std::filesystem::path &image, const std::string &label, std::uint32_t volume_id);

private:
    /// @brief A node with its directory entry and the clusters it occupies.
    struct Placed
    {
        /// @brief Directory or file of the builder.
        const Node *node = nullptr;
        /// @brief Space-padded 8.3 name.
        std::array<char, 11> short_name{};
        /// @brief Whether long-name entries precede the 8.3 entry.
        bool long_name = false;
        /// @brief First cluster (0 for an empty file).
        std::uint32_t cluster = 0;
        /// @brief Number of contiguous clusters.
        std::uint64_t clusters = 0;
        /// @brief File size in bytes (0 for directories).
        std::uint64_t size = 0;
        /// @brief Modification time.
        std::time_t when = 0;
        /// @brief Indexes of the children of a directory.
        std::vector<std::size_t> children;
        /// @brief Index of the parent directory (0, the root, for the root itself).
        std::size_t parent = 0;
    };

    /// @brief Gives every node its 8.3 name (an alias with long-name entries when the name is
    /// no plain 8.3 name), its size, and its time, directory by directory from the root.
    /// @throws std::runtime_error If a source file cannot be read.
    void place_nodes();

    /// @brief Gives the directories and files contiguous clusters in placing order.
    /// @throws std::runtime_error If the content needs more clusters than the volume has.
    void allocate_clusters();

    /// @brief Computes where a cluster starts in the image.
    /// @param cluster Cluster number (2 or more).
    /// @return Byte offset in the image.
    /// @throws None.
    [[nodiscard]] std::uint64_t cluster_offset(std::uint64_t cluster) const;

    /// @brief Writes the boot sector, FSInfo, and their backups (sectors 6 and 7).
    /// @param file Open image.
    /// @param volume_label Space-padded 11-byte volume label.
    /// @param volume_id Volume serial number.
    /// @throws std::runtime_error If writing fails.
    void write_reserved_sectors(const File &file, const std::string &volume_label,
                                std::uint32_t volume_id) const;

    /// @brief Writes both FATs, fully, so stale data in the image cannot survive.
    /// @param file Open image.
    /// @throws std::runtime_error If writing fails.
    void write_fats(const File &file) const;

    /// @brief Copies a file's data into its clusters.
    /// @param file Open image.
    /// @param item Placed file.
    /// @throws std::runtime_error If the source cannot be read or writing fails.
    void copy_file_data(const File &file, const Placed &item) const;

    /// @brief Writes a directory's entries: the volume label in the root, "." and ".."
    /// elsewhere, then the entries of its children.
    /// @param file Open image.
    /// @param index Index of the placed directory.
    /// @param volume_label Space-padded 11-byte volume label.
    /// @throws std::runtime_error If writing fails.
    void write_directory(const File &file, std::size_t index,
                         const std::string &volume_label) const;

    const Node &root_;
    std::uint64_t offset_bytes_ = 0;
    std::uint64_t size_bytes_ = 0;
    FatGeometry geometry_;
    std::vector<Placed> placed_;
    /// @brief First cluster after the allocated ones.
    std::uint64_t next_cluster_ = 2;
};

FatImageBuilder::VolumeWrite::VolumeWrite(const Node &root, std::uint64_t offset_bytes,
                                          std::uint64_t size_bytes)
    : root_(root)
    , offset_bytes_(offset_bytes)
    , size_bytes_(size_bytes)
    , geometry_(fat_geometry(size_bytes))
{
}

void FatImageBuilder::VolumeWrite::run(const std::filesystem::path &image, const std::string &label,
                                       std::uint32_t volume_id)
{
    place_nodes();
    allocate_clusters();

    const File file = open_image(image, true);
    std::string volume_label = upper(label).substr(0, 11);
    volume_label.resize(11, ' ');
    write_reserved_sectors(file, volume_label, volume_id);
    write_fats(file);

    // Directories and file data.
    for (std::size_t index = 0; index < placed_.size(); ++index)
    {
        const Placed &item = placed_[index];
        if (!item.node->directory)
            copy_file_data(file, item);
        else
            write_directory(file, index, volume_label);
    }
}

void FatImageBuilder::VolumeWrite::place_nodes()
{
    // Short names and entry counts per directory, then contiguous clusters.
    placed_.push_back(Placed{.node = &root_,
                             .short_name = {},
                             .long_name = false,
                             .cluster = 0,
                             .clusters = 0,
                             .size = 0,
                             .when = std::time(nullptr),
                             .children = {},
                             .parent = 0});
    for (std::size_t index = 0; index < placed_.size(); ++index)
    {
        std::set<std::string> used;
        const Node *node = placed_[index].node;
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
                struct stat info{};
                if (::stat(child.source.c_str(), &info) != 0)
                    throw std::runtime_error("Unable to read " + child.source.string());
                item.size = static_cast<std::uint64_t>(info.st_size);
                item.when = info.st_mtime;
            }
            children.push_back(placed_.size());
            placed_.push_back(item);
        }
        placed_[index].children = std::move(children);
    }
}

void FatImageBuilder::VolumeWrite::allocate_clusters()
{
    for (std::size_t index = 0; index < placed_.size(); ++index)
    {
        Placed &item = placed_[index];
        std::uint64_t bytes = item.size;
        if (item.node->directory)
        {
            std::uint64_t entries = index == 0 ? 1 : 2; // label, or "." and ".."
            for (const std::size_t child : item.children)
                entries +=
                    1 +
                    (placed_[child].long_name ? (placed_[child].node->name.size() + 12) / 13 : 0);
            bytes = std::max<std::uint64_t>(entries * 32, 1);
        }
        item.clusters = (bytes + geometry_.cluster_bytes - 1) / geometry_.cluster_bytes;
        if (item.clusters > 0)
        {
            item.cluster = static_cast<std::uint32_t>(next_cluster_);
            next_cluster_ += item.clusters;
        }
    }
    if (next_cluster_ - 2 > geometry_.cluster_count)
        throw std::runtime_error("The ESP content does not fit into " +
                                 std::to_string(size_bytes_ / (std::uint64_t{1024} * 1024)) +
                                 " MiB.");
}

std::uint64_t FatImageBuilder::VolumeWrite::cluster_offset(std::uint64_t cluster) const
{
    return offset_bytes_ +
           (geometry_.data_start + (cluster - 2) * geometry_.sectors_per_cluster) * kSector;
}

void FatImageBuilder::VolumeWrite::write_reserved_sectors(const File &file,
                                                          const std::string &volume_label,
                                                          std::uint32_t volume_id) const
{
    std::vector<std::uint8_t> reserved(kFatReservedSectors * kSector, 0);
    std::uint8_t *boot = reserved.data();
    boot[0] = 0xEB;
    boot[1] = 0x58;
    boot[2] = 0x90;
    std::copy_n("ALFSNEXT", 8, boot + 3);
    put16(boot + 11, static_cast<std::uint16_t>(kSector));
    boot[13] = static_cast<std::uint8_t>(geometry_.sectors_per_cluster);
    put16(boot + 14, static_cast<std::uint16_t>(kFatReservedSectors));
    boot[16] = 2;
    boot[21] = 0xF8;
    put16(boot + 24, 63);
    put16(boot + 26, 255);
    put32(boot + 28, static_cast<std::uint32_t>(offset_bytes_ / kSector));
    put32(boot + 32, static_cast<std::uint32_t>(geometry_.total_sectors));
    put32(boot + 36, static_cast<std::uint32_t>(geometry_.fat_sectors));
    put32(boot + 44, 2);
    put16(boot + 48, 1);
    put16(boot + 50, 6);
    boot[64] = 0x80;
    boot[66] = 0x29;
    put32(boot + 67, volume_id);
    std::memcpy(boot + 71, volume_label.data(), 11);
    std::copy_n("FAT32   ", 8, boot + 82);
    boot[510] = 0x55;
    boot[511] = 0xAA;
    std::uint8_t *info = reserved.data() + kSector;
    put32(info, 0x41615252U);
    put32(info + 484, 0x61417272U);
    put32(info + 488, static_cast<std::uint32_t>(geometry_.cluster_count - (next_cluster_ - 2)));
    put32(info + 492, static_cast<std::uint32_t>(next_cluster_));
    put32(info + 508, 0xAA550000U);
    std::memcpy(reserved.data() + 6 * kSector, reserved.data(), 2 * kSector);
    write_at(file, offset_bytes_, reserved.data(), reserved.size());
}

void FatImageBuilder::VolumeWrite::write_fats(const File &file) const
{
    std::vector<std::uint8_t> fat(geometry_.fat_sectors * kSector, 0);
    put32(fat.data(), 0x0FFFFFF8U);
    put32(&fat[4], kFatEnd);
    for (const Placed &item : placed_)
    {
        for (std::uint64_t step = 0; step < item.clusters; ++step)
        {
            const std::uint64_t cluster = item.cluster + step;
            put32(&fat[cluster * 4],
                  step + 1 == item.clusters ? kFatEnd : static_cast<std::uint32_t>(cluster + 1));
        }
    }
    for (std::uint64_t copy = 0; copy < 2; ++copy)
        write_at(file,
                 offset_bytes_ + (kFatReservedSectors + copy * geometry_.fat_sectors) * kSector,
                 fat.data(), fat.size());
}

void FatImageBuilder::VolumeWrite::copy_file_data(const File &file, const Placed &item) const
{
    if (item.size == 0)
        return;
    File source;
    source.path = item.node->source.string();
    source.fd = ::open(item.node->source.c_str(), O_RDONLY | O_CLOEXEC);
    if (source.fd < 0)
        throw std::runtime_error("Unable to read " + source.path + ": " + core::errno_text(errno));
    std::vector<std::uint8_t> buffer(1 << 20);
    std::uint64_t copied = 0;
    while (copied < item.size)
    {
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), item.size - copied));
        read_at(source, copied, buffer.data(), chunk);
        write_at(file, cluster_offset(item.cluster) + copied, buffer.data(), chunk);
        copied += chunk;
    }
}

void FatImageBuilder::VolumeWrite::write_directory(const File &file, std::size_t index,
                                                   const std::string &volume_label) const
{
    const Placed &item = placed_[index];
    std::vector<std::uint8_t> data(item.clusters * geometry_.cluster_bytes, 0);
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
        const std::uint32_t parent_cluster = item.parent == 0 ? 0 : placed_[item.parent].cluster;
        append(name_entries("..", dot, false, kAttrDirectory, parent_cluster, 0, item.when)[0]);
    }
    for (const std::size_t child_index : item.children)
    {
        const Placed &child = placed_[child_index];
        for (const auto &entry : name_entries(
                 child.node->name, child.short_name, child.long_name,
                 child.node->directory ? kAttrDirectory : kAttrArchive, child.cluster,
                 child.node->directory ? 0 : static_cast<std::uint32_t>(child.size), child.when))
            append(entry);
    }
    write_at(file, cluster_offset(item.cluster), data.data(), data.size());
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
    VolumeWrite volume(root_, offset_bytes, size_bytes);
    volume.run(image, label, volume_id);
}
} // namespace alfs::runner
