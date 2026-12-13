#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
    /// @brief Sector size used by alfs-next disk images.
    inline constexpr std::uint64_t kDiskSectorBytes = 512;

    /// @brief CRC-32 (IEEE 802.3, as used by GPT).
    /// @param data Bytes to checksum.
    /// @param size Number of bytes.
    /// @param crc Running value (0 to start).
    /// @return Updated CRC.
    /// @throws None.
    [[nodiscard]] std::uint32_t crc32_ieee(const void *data, std::size_t size,
                                           std::uint32_t crc = 0);

    /// @brief Converts "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" to GPT byte order.
    ///
    /// @details The first three fields are stored little-endian, the last two
    /// as written (mixed-endian, as in the UEFI specification).
    ///
    /// @param text GUID text (case-insensitive).
    /// @return 16 bytes.
    /// @throws std::runtime_error If @p text is not a GUID.
    [[nodiscard]] std::array<std::uint8_t, 16> guid_to_bytes(std::string_view text);

    /// @brief Converts 16 GPT-ordered bytes back to upper-case GUID text.
    /// @param bytes GUID bytes.
    /// @return GUID text.
    /// @throws None.
    [[nodiscard]] std::string guid_to_string(const std::array<std::uint8_t, 16> &bytes);

    /// @brief One GPT partition.
    struct GptPartition
    {
        std::string type_guid;
        std::string unique_guid;
        /// @brief First sector.
        std::uint64_t first_lba = 0;
        /// @brief Last sector (inclusive).
        std::uint64_t last_lba = 0;
        /// @brief Name (ASCII, at most 36 characters).
        std::string name;
        std::uint64_t attributes = 0;
    };

    /// @brief Writes a protective MBR and primary and backup GPTs (replaces sfdisk).
    ///
    /// @details 128 entries of 128 bytes; usable sectors 34 .. total-34. The
    /// first 440 bytes of the MBR stay untouched for a BIOS boot loader.
    ///
    /// @param image Existing image file of at least @p total_sectors sectors.
    /// @param total_sectors Disk size in 512-byte sectors.
    /// @param disk_guid Disk GUID.
    /// @param partitions Partitions, in table order.
    /// @throws std::runtime_error If the layout is invalid or writing fails.
    void write_gpt(const std::filesystem::path &image, std::uint64_t total_sectors,
                   const std::string &disk_guid, const std::vector<GptPartition> &partitions);

    /// @brief A GPT read back from an image.
    struct GptTable
    {
        std::string disk_guid;
        std::uint64_t first_usable_lba = 0;
        std::uint64_t last_usable_lba = 0;
        std::vector<GptPartition> partitions;
    };

    /// @brief Reads and validates the primary and backup GPT of an image.
    /// @param image Image file.
    /// @return Disk GUID, usable range, and the non-empty partitions.
    /// @throws std::runtime_error If a signature, CRC, or the backup copy is wrong.
    [[nodiscard]] GptTable read_gpt(const std::filesystem::path &image);

    /// @brief Builds a FAT32 file system (replaces mkfs.vfat, mmd, and mcopy).
    ///
    /// @details Directories and files are laid out contiguously; names that
    /// are not plain upper-case 8.3 names get VFAT long-name entries. Only
    /// ASCII names are supported. Clusters are 512 bytes up to 260 MiB, 4 KiB
    /// up to 8 GiB, 8 KiB up to 16 GiB, and 16 KiB above (Microsoft's defaults); the volume needs at
    /// least 65525 clusters (about 33 MiB) to be FAT32.
    class FatImageBuilder
    {
    public:
        /// @brief Adds a directory (parents are created as needed).
        /// @param path Slash-separated path such as "EFI/BOOT".
        /// @throws std::runtime_error For invalid names.
        void add_directory(const std::string &path);

        /// @brief Adds a file copied from disk (parents are created as needed).
        /// @param path Slash-separated destination such as "EFI/BOOT/BOOTX64.EFI".
        /// @param source Regular file to copy.
        /// @throws std::runtime_error For invalid names or unreadable sources.
        void add_file(const std::string &path, const std::filesystem::path &source);

        /// @brief Writes the file system into an image file.
        /// @param image Existing image file (extended when needed).
        /// @param offset_bytes Byte offset of the file system (partition start).
        /// @param size_bytes File system size.
        /// @param label Volume label (up to 11 characters).
        /// @param volume_id Volume serial number.
        /// @throws std::runtime_error If it does not fit or writing fails.
        void write(const std::filesystem::path &image, std::uint64_t offset_bytes,
                   std::uint64_t size_bytes, const std::string &label,
                   std::uint32_t volume_id) const;

    private:
        struct Node
        {
            std::string name;
            bool directory = true;
            std::filesystem::path source;
            std::vector<Node> children;
        };
        Node &directory_node(const std::string &path);
        Node root_;
    };

    /// @brief One entry of a FAT directory listing.
    struct FatDirectoryEntry
    {
        /// @brief Long name if present, the 8.3 name otherwise.
        std::string name;
        bool directory = false;
        std::uint32_t size = 0;
    };

    /// @brief Lists a directory of a FAT32 file system in an image.
    /// @param image Image file.
    /// @param offset_bytes Byte offset of the file system.
    /// @param path Slash-separated directory ("" for the root).
    /// @return Entries other than "." and "..", in directory order.
    /// @throws std::runtime_error If the file system or path is invalid.
    [[nodiscard]] std::vector<FatDirectoryEntry> list_fat_directory(
        const std::filesystem::path &image, std::uint64_t offset_bytes,
        const std::string &path);

    /// @brief Reads a file from a FAT32 file system in an image.
    /// @param image Image file.
    /// @param offset_bytes Byte offset of the file system.
    /// @param path Slash-separated file path.
    /// @return File content.
    /// @throws std::runtime_error If the file system or path is invalid.
    [[nodiscard]] std::string read_fat_file(const std::filesystem::path &image,
                                            std::uint64_t offset_bytes, const std::string &path);

    /// @brief Installs GRUB for BIOS boot into a GPT image (replaces grub-bios-setup).
    ///
    /// @details Does what grub-bios-setup does for a disk with a BIOS boot
    /// partition, without probing host devices (which fails for images on
    /// tmpfs): boot.img goes into the MBR boot code (the BPB area, disk
    /// signature, and partition table of the image are kept, the boot-drive
    /// check is replaced by NOPs, and the core.img start sector is patched
    /// in), and core.img is written to the BIOS boot partition with its
    /// first-sector block list pointing at the following sectors. No
    /// Reed-Solomon codes are added (like grub-install --no-rs-codes).
    ///
    /// @param image Image file with a GPT already written.
    /// @param boot_img GRUB i386-pc boot.img (512 bytes).
    /// @param core_img GRUB i386-pc core.img from grub-mkimage.
    /// @param embed_lba First sector of the BIOS boot partition.
    /// @param embed_sectors Size of the BIOS boot partition in sectors.
    /// @throws std::runtime_error If the images look wrong or core.img does not fit.
    void install_grub_bios(const std::filesystem::path &image,
                           const std::filesystem::path &boot_img,
                           const std::filesystem::path &core_img, std::uint64_t embed_lba,
                           std::uint64_t embed_sectors);
} // namespace alfs::runner
