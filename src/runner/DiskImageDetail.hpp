#pragma once

/// @file
/// @brief Internal declarations shared by the DiskImage*.cpp files; not installed.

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
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/// @brief Helpers shared between the DiskImage implementation files.
namespace alfs::runner::detail
{

constexpr std::uint8_t kAttrVolume = 0x08;

constexpr std::uint8_t kAttrDirectory = 0x10;

constexpr std::uint8_t kAttrLongName = 0x0F;

/// @brief Owns a file descriptor and closes it on destruction.
struct File
{
    int fd = -1;
    std::string path;
    File() = default;
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    /// @brief Takes over the descriptor; @p other no longer closes it.
    /// @param other Source; left without a descriptor.
    /// @throws None.
    File(File &&other) noexcept
        : fd(std::exchange(other.fd, -1))
        , path(std::move(other.path))
    {
    }
    File &operator=(File &&) = delete;
    ~File()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

/// @brief Splits "a/b/c" into components, ignoring empty ones.
/// @param path Slash-separated path.
/// @return Components.
/// @throws None.
std::vector<std::string> split_path(const std::string &path);

/// @brief Upper-cases ASCII for case-insensitive comparisons.
/// @param text Text.
/// @return Upper-case copy.
/// @throws None.
std::string upper(std::string text);

/// @brief Opens an image file.
/// @param image Image path.
/// @param writable Open for reading and writing instead of read-only.
/// @return The open file.
/// @throws std::runtime_error If the file cannot be opened.
File open_image(const std::filesystem::path &image, bool writable);

/// @brief Writes all bytes at an offset, retrying short writes.
/// @param file Open file.
/// @param offset Byte offset.
/// @param data Bytes to write.
/// @param size Number of bytes.
/// @throws std::runtime_error If writing fails.
void write_at(const File &file, std::uint64_t offset, const void *data, std::size_t size);

/// @brief Reads exactly @p size bytes at an offset.
/// @param file Open file.
/// @param offset Byte offset.
/// @param data Destination buffer.
/// @param size Number of bytes.
/// @throws std::runtime_error On read errors or a premature end of file.
void read_at(const File &file, std::uint64_t offset, void *data, std::size_t size);

/// @brief Stores a little-endian 16-bit value.
/// @param at Destination.
/// @param value Value.
/// @throws None.
void put16(std::uint8_t *at, std::uint16_t value);

/// @brief Stores a little-endian 32-bit value.
/// @param at Destination.
/// @param value Value.
/// @throws None.
void put32(std::uint8_t *at, std::uint32_t value);

/// @brief Loads a little-endian 16-bit value.
/// @param at Source.
/// @return Value.
/// @throws None.
std::uint16_t get16(const std::uint8_t *at);

/// @brief Loads a little-endian 32-bit value.
/// @param at Source.
/// @return Value.
/// @throws None.
std::uint32_t get32(const std::uint8_t *at);

} // namespace alfs::runner::detail
