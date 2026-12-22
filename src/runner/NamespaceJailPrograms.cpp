#include "alfs/core/CpuPreset.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Returns the directory of the running alfs-builder.
/// @return Directory of `/proc/self/exe`, or no value when it cannot be read.
/// @throws None.
std::optional<std::filesystem::path> executable_directory()
{
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error)
        return std::nullopt;
    return executable.parent_path();
}

/// @brief Reads a path from the environment.
/// @param variable Variable name, such as `ALFS_CHOWN_SHIM`.
/// @return The value, or no value when the variable is unset or empty.
/// @throws None.
std::optional<std::filesystem::path> environment_path(const char *variable)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
    const char *value = std::getenv(variable);
    if (value == nullptr || *value == '\0')
        return std::nullopt;
    return std::filesystem::path(value);
}

/// @brief Lists where a preload library built with alfs-next may be.
///
/// @details The override variable first, then next to alfs-builder (build
/// tree), then `../libexec/alfs-next/` and `../lib/alfs-next/` relative to it
/// (installed); @p subdirectory is appended to each directory.
///
/// @param override_variable Environment variable that names the library.
/// @param subdirectory Directory below each location (`lib32`), or empty.
/// @param name File name of the library.
/// @return Candidates in lookup order; the caller appends the configured paths.
/// @throws std::bad_alloc If the list cannot be allocated.
std::vector<std::filesystem::path> library_candidates(const char *override_variable,
                                                      std::string_view subdirectory,
                                                      std::string_view name)
{
    std::vector<std::filesystem::path> candidates;
    if (std::optional<std::filesystem::path> override_path = environment_path(override_variable))
        candidates.push_back(std::move(*override_path));
    if (const std::optional<std::filesystem::path> directory = executable_directory())
    {
        candidates.push_back(*directory / subdirectory / name);
        candidates.push_back(*directory / ".." / "libexec" / "alfs-next" / subdirectory / name);
        candidates.push_back(*directory / ".." / "lib" / "alfs-next" / subdirectory / name);
    }
    return candidates;
}

/// @brief Tells whether a file is a 32-bit little-endian x86 ELF object.
/// @param path File to read.
/// @return True for `ELFCLASS32`, `ELFDATA2LSB`, and `EM_386`.
/// @throws None.
bool is_x86_32_elf(const std::filesystem::path &path)
{
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (descriptor < 0)
        return false;
    // e_ident (16 bytes), e_type (2), e_machine (2).
    std::array<unsigned char, 20> header{};
    const ssize_t count = ::pread(descriptor, header.data(), header.size(), 0);
    ::close(descriptor);
    constexpr unsigned char kElfClass32 = 1;
    constexpr unsigned char kLittleEndian = 1;
    constexpr unsigned char kMachine386 = 3;
    return std::cmp_equal(count, header.size()) && header[0] == 0x7f && header[1] == 'E' &&
           header[2] == 'L' && header[3] == 'F' && header[4] == kElfClass32 &&
           header[5] == kLittleEndian && header[18] == kMachine386 && header[19] == 0;
}

/// @brief Returns the first candidate that is a usable library.
/// @param candidates Paths in lookup order.
/// @param x86_32 Whether the library must be a 32-bit x86 ELF object.
/// @return Absolute normalized path, or an empty path when none fits.
/// @throws None.
std::filesystem::path first_library(const std::vector<std::filesystem::path> &candidates,
                                    bool x86_32)
{
    for (const std::filesystem::path &candidate : candidates)
    {
        std::error_code status_error;
        if (std::filesystem::is_regular_file(candidate, status_error) &&
            (!x86_32 || is_x86_32_elf(candidate)))
            return std::filesystem::absolute(candidate).lexically_normal();
    }
    return {};
}

/// @brief Returns the first candidate that is an executable regular file.
/// @param candidates Paths in lookup order.
/// @param allow_set_user_id Whether a set-user-ID file may be chosen.
/// @return Absolute normalized path, or an empty path when none fits.
/// @throws None.
std::filesystem::path first_program(const std::vector<std::filesystem::path> &candidates,
                                    bool allow_set_user_id)
{
    for (const std::filesystem::path &candidate : candidates)
    {
        struct stat info{};
        if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            (allow_set_user_id || (info.st_mode & S_ISUID) == 0) &&
            ::access(candidate.c_str(), X_OK) == 0)
            return std::filesystem::absolute(candidate).lexically_normal();
    }
    return {};
}

/// @brief Lists where a program installed in `libexec/alfs-next` may be.
/// @param name File name of the program.
/// @return `libexec/alfs-next/` next to alfs-builder (build tree), then
///         `../libexec/alfs-next/` and `../lib/alfs-next/` relative to it.
/// @throws std::bad_alloc If the list cannot be allocated.
std::vector<std::filesystem::path> libexec_candidates(std::string_view name)
{
    std::vector<std::filesystem::path> candidates;
    if (const std::optional<std::filesystem::path> directory = executable_directory())
    {
        candidates.push_back(*directory / "libexec" / "alfs-next" / name);
        candidates.push_back(*directory / ".." / "libexec" / "alfs-next" / name);
        candidates.push_back(*directory / ".." / "lib" / "alfs-next" / name);
    }
    return candidates;
}
} // namespace

TargetAbi target_abi_for_arch([[maybe_unused]] std::string_view target_arch)
{
#if defined(__x86_64__) && !defined(__ILP32__)
    if (core::is_x86_32_arch(target_arch))
        return TargetAbi::Ia32;
#endif
    return TargetAbi::Native;
}

std::filesystem::path ownership_recorder_path(TargetAbi abi)
{
    if (abi == TargetAbi::Ia32)
    {
        // NOLINTNEXTLINE(misc-const-correctness): the #ifdef paths below need gcc-multilib.
        std::vector<std::filesystem::path> candidates =
            library_candidates("ALFS_CHOWN_SHIM32", kLib32Directory, kOwnershipRecorderName);
#ifdef ALFS_CHOWN_SHIM32_INSTALL_PATH
        candidates.emplace_back(ALFS_CHOWN_SHIM32_INSTALL_PATH);
#endif
#ifdef ALFS_CHOWN_SHIM32_BUILD_PATH
        candidates.emplace_back(ALFS_CHOWN_SHIM32_BUILD_PATH);
#endif
        return first_library(candidates, true);
    }
    std::vector<std::filesystem::path> candidates =
        library_candidates("ALFS_CHOWN_SHIM", {}, kOwnershipRecorderName);
#ifdef ALFS_CHOWN_SHIM_INSTALL_PATH
    candidates.emplace_back(ALFS_CHOWN_SHIM_INSTALL_PATH);
#endif
#ifdef ALFS_CHOWN_SHIM_BUILD_PATH
    candidates.emplace_back(ALFS_CHOWN_SHIM_BUILD_PATH);
#endif
    return first_library(candidates, false);
}

std::filesystem::path machine_name_shim_path()
{
    // NOLINTNEXTLINE(misc-const-correctness): the #ifdef paths below need gcc-multilib.
    std::vector<std::filesystem::path> candidates =
        library_candidates("ALFS_UNAME_SHIM32", kLib32Directory, kMachineNameShimName);
#ifdef ALFS_UNAME_SHIM32_INSTALL_PATH
    candidates.emplace_back(ALFS_UNAME_SHIM32_INSTALL_PATH);
#endif
#ifdef ALFS_UNAME_SHIM32_BUILD_PATH
    candidates.emplace_back(ALFS_UNAME_SHIM32_BUILD_PATH);
#endif
    return first_library(candidates, true);
}

std::filesystem::path ia32_probe_path()
{
    std::vector<std::filesystem::path> candidates;
    if (std::optional<std::filesystem::path> override_path = environment_path("ALFS_IA32_PROBE"))
        candidates.push_back(std::move(*override_path));
    const std::vector<std::filesystem::path> installed = libexec_candidates(kIa32ProbeName);
    candidates.insert(candidates.end(), installed.begin(), installed.end());
#ifdef ALFS_IA32_PROBE_INSTALL_PATH
    candidates.emplace_back(ALFS_IA32_PROBE_INSTALL_PATH);
#endif
#ifdef ALFS_IA32_PROBE_BUILD_PATH
    candidates.emplace_back(ALFS_IA32_PROBE_BUILD_PATH);
#endif
    return first_program(candidates, false);
}

std::filesystem::path bundled_bubblewrap_path()
{
    std::vector<std::filesystem::path> candidates = libexec_candidates("bwrap");
#ifdef ALFS_BWRAP_INSTALL_PATH
    candidates.emplace_back(ALFS_BWRAP_INSTALL_PATH);
#endif
#ifdef ALFS_BWRAP_BUILD_PATH
    candidates.emplace_back(ALFS_BWRAP_BUILD_PATH);
#endif
    return first_program(candidates, false);
}

std::filesystem::path bubblewrap_program_path(std::string_view search_path)
{
    if (std::optional<std::filesystem::path> override_path = environment_path("ALFS_BWRAP"))
        return std::move(*override_path);
    if (std::filesystem::path bundled = bundled_bubblewrap_path(); !bundled.empty())
        return bundled;
    std::string path_list(search_path);
    if (path_list.empty())
    {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
        const char *path = std::getenv("PATH");
        path_list = path != nullptr ? path : "/usr/local/bin:/usr/bin:/bin";
    }
    std::size_t start = 0;
    while (start <= path_list.size())
    {
        std::size_t end = path_list.find(':', start);
        if (end == std::string::npos)
            end = path_list.size();
        if (end > start)
        {
            const std::filesystem::path candidate =
                std::filesystem::path(path_list.substr(start, end - start)) / "bwrap";
            struct stat info{};
            // A directory named bwrap passes X_OK too.
            if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
                ::access(candidate.c_str(), X_OK) == 0)
                return candidate;
        }
        start = end + 1;
    }
    return "bwrap";
}
} // namespace alfs::runner
