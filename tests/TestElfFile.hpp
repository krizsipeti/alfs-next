#pragma once

/// @file
/// @brief Fake ELF shared libraries for the tests of the 32-bit x86 library lookup.

#include <array>
#include <filesystem>
#include <fstream>
#include <ios>
#include <stdexcept>

namespace alfs::test
{
/// @brief Writes a file that starts with the ELF header of an x86 shared library.
///
/// @details The library lookup of the 32-bit preload libraries reads only the
/// header (class, byte order, machine), so a header alone stands in for a library.
/// @param path File to write.
/// @param x86_32 True for 32-bit x86 (`ELFCLASS32`, `EM_386`), false for x86_64
///        (`ELFCLASS64`, `EM_X86_64`).
/// @throws std::runtime_error If the file cannot be written.
inline void write_elf_library_header(const std::filesystem::path &path, bool x86_32)
{
    std::array<char, 64> header{};
    header[0] = '\x7f';
    header[1] = 'E';
    header[2] = 'L';
    header[3] = 'F';
    header[4] = x86_32 ? 1 : 2; // ELFCLASS32 or ELFCLASS64
    header[5] = 1;              // ELFDATA2LSB
    header[6] = 1;              // EV_CURRENT
    header[16] = 3;             // ET_DYN
    header[18] = x86_32 ? 3 : 62;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(header.data(), header.size());
    file.close();
    if (!file)
        throw std::runtime_error("cannot write " + path.string());
}
} // namespace alfs::test
