#pragma once

#include <map>
#include <string>
#include <string_view>

namespace alfs::core
{
/// @brief linux-firmware release used when the newest one cannot be looked up or found in the
/// cache.
inline constexpr std::string_view kFallbackFirmwareRevision = "20261124";
/// @brief Intel microcode release used when the newest one cannot be looked up or found in the
///        cache.
inline constexpr std::string_view kFallbackIntelMicrocodeRevision = "microcode-20261110";

/// @brief The `[firmware]` table: where the kernel's built-in firmware comes from.
///
/// @details The files `CONFIG_EXTRA_FIRMWARE` lists are fetched from one
/// release tag or commit. An empty revision means the newest release, which
/// the build looks up upstream (`runner::resolve_firmware_settings`); a tag
/// pins a release, and a branch is resolved to its newest commit at each build.
struct FirmwareSettings
{
    /// @brief linux-firmware tag (`20261124`), branch, or commit; empty for the newest release.
    std::string revision;
    /// @brief Intel microcode tag (`microcode-20261110`), branch, or commit; empty for the newest
    ///        release.
    std::string intel_microcode_revision;
    /// @brief Expected lowercase SHA-256 by firmware path (`amd-ucode/microcode_amd.bin`).
    ///
    /// A listed file must match; the digests recorded at the first download
    /// check the others.
    std::map<std::string, std::string> sha256;

    /// @brief Returns the linux-firmware revision, with the fallback release for an empty one.
    /// @details The build replaces an empty revision with the newest release
    /// first; the fallback only applies when that is not possible.
    /// @return #revision, or kFallbackFirmwareRevision when it is empty.
    /// @throws std::bad_alloc If the string cannot be allocated.
    [[nodiscard]] std::string effective_revision() const;

    /// @brief Returns the Intel microcode revision, with the fallback release for an empty one.
    /// @return #intel_microcode_revision, or kFallbackIntelMicrocodeRevision when it is empty.
    /// @throws std::bad_alloc If the string cannot be allocated.
    [[nodiscard]] std::string effective_intel_microcode_revision() const;

    /// @brief Compares every field.
    bool operator==(const FirmwareSettings &) const = default;
};

/// @brief Tells whether a text can name a firmware release tag, branch, or commit.
/// @details Letters, digits, `.`, `_`, and `-`, not starting with `.` or `-`,
/// at most 100 characters: the revision goes into URLs and a cache directory name.
/// @param revision Candidate tag.
/// @return True for a usable tag.
/// @throws None.
[[nodiscard]] bool is_valid_firmware_revision(std::string_view revision);

/// @brief Tells whether a text is a SHA-256 digest written as 64 hexadecimal digits.
/// @param digest Candidate digest, in either case.
/// @return True for 64 hexadecimal digits.
/// @throws None.
[[nodiscard]] bool is_sha256_hex(std::string_view digest);
} // namespace alfs::core
