#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace alfs::runner
{
    /// @brief Supported binary package output formats.
    enum class PackageFormat
    {
        None,
        TarZst,
        Deb,
        Pacman
    };

    /// @brief Parses a package format string into a PackageFormat enum.
    ///
    /// @param value Format string ("none", "tar.zst", "deb", or "pacman").
    /// @return Parsed PackageFormat value.
    /// @throws std::runtime_error If `value` is not a recognized package format.
    [[nodiscard]] PackageFormat parse_package_format(std::string_view value);

    /// @brief Converts a PackageFormat enum to its canonical string representation.
    ///
    /// @param format PackageFormat value to convert.
    /// @return Canonical lowercase format string.
    /// @throws None.
    [[nodiscard]] std::string to_string(PackageFormat format);

    /// @brief Options controlling binary package generation.
    struct PackageExportOptions
    {
        PackageFormat format = PackageFormat::None;
        std::filesystem::path output_dir = "./packages";
        std::string target_arch = "x86_64";
        std::string distro_name = "custom-lfs";
    };

    /// @brief Numeric UID/GID ownership pair for a tar archive entry.
    struct ArchiveOwnership
    {
        std::uint64_t uid = 0;
        std::uint64_t gid = 0;
    };

    /// @brief Maps numeric UID/GID values to account names from rootfs /etc/passwd and /etc/group.
    struct ArchiveAccountNames
    {
        std::map<std::uint64_t, std::string> users;
        std::map<std::uint64_t, std::string> groups;
    };

    /// @brief Loads UID->username and GID->groupname mappings from rootfs /etc/passwd and /etc/group.
    ///
    /// @param rootfs Target root filesystem directory.
    /// @return Populated ArchiveAccountNames.
    /// @throws None.
    [[nodiscard]] ArchiveAccountNames load_archive_account_names(
        const std::filesystem::path &rootfs);

    /// @brief Rewrites POSIX/PAX tar headers in `input_tar` with ownership from `ownership` and `account_names`.
    ///
    /// Archive member headers are decoded with octal and GNU base-256 numeric
    /// fields, and PAX (`x`), GNU long-name (`L`) and GNU long-link (`K`)
    /// extension headers are carried over so the member path is resolved before
    /// ownership lookup. Rewritten members receive octal `uid`/`gid` fields,
    /// 32-byte `uname`/`gname` names resolved from `account_names`, and a PAX
    /// ownership extension injecting `uid`, `gid`, `uname` and `gname` records so
    /// archives stay correct for IDs that overflow the header fields.
    ///
    /// @param input_tar Path to the input POSIX tar archive.
    /// @param output_tar Path to the output ownership-rewritten tar archive.
    /// @param ownership Map from normalized in-chroot path to ArchiveOwnership.
    /// @param account_names Map of numeric UIDs/GIDs to account names.
    /// @throws std::runtime_error If reading, rewriting, or writing the tar archive fails.
    void rewrite_tar_ownership(
        const std::filesystem::path &input_tar,
        const std::filesystem::path &output_tar,
        const std::map<std::string, ArchiveOwnership> &ownership,
        const ArchiveAccountNames &account_names);

    /// @brief Exports a binary package from a PackageManifest and rootfs.
    ///
    /// @param node PackageNode metadata for naming, version, and description.
    /// @param manifest Recorded PackageManifest for the package.
    /// @param rootfs Target root filesystem directory containing the installed files.
    /// @param options Export format, output directory, and architecture options.
    /// @return Path to the generated binary package file.
    /// @throws std::runtime_error If format is None, manifest is empty, or packaging fails.
    [[nodiscard]] std::filesystem::path export_binary_package(
        const core::PackageNode &node,
        const PackageManifest &manifest,
        const std::filesystem::path &rootfs,
        const PackageExportOptions &options);
} // namespace alfs::runner
