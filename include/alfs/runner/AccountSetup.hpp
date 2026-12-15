#pragma once

#include "alfs/core/Accounts.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::runner
{

/// @brief Path, relative to the target root, of the `chpasswd -e` input written for one run.
/// @details The file is created with mode 0600 just before the account step and
/// removed right after it, so password hashes never appear in a script, a
/// command line, or a log.
inline constexpr std::string_view kAccountPasswordFile = "root/.alfs-chpasswd";

/// @brief First line of every sudoers drop-in alfs-next writes; only such files are removed.
inline constexpr std::string_view kSudoersMarker =
    "# Written by alfs-next ([[users]] in distro.toml)";

/// @brief Which part of the accounts a run of the account script applies.
enum class AccountPass : std::uint8_t
{
    /// @brief Users, groups, and passwords; runs before the first package after the base
    ///        system, so book commands that name `<username>` find the user.
    Users,
    /// @brief Everything, sudo rules included; runs after the last package, when sudo and
    ///        the groups that later packages create exist.
    Final,
};

/// @brief Builds the bash script that creates or updates the configured accounts.
/// @details Run as root inside the target chroot. It is idempotent: existing
/// users get the shell and the supplementary groups appended (`usermod -a -G`,
/// so group memberships that packages added stay), new ones are created with `useradd -m`;
/// supplementary groups missing on the target are skipped with a warning;
/// passwords are set with `chpasswd -e` from @p password_file (when any hash is
/// configured, else the file is not read); `expire_password` runs `chage -d 0`;
/// sudo rules go to `/etc/sudoers.d/<user>` (mode 0440) after `visudo -cf`
/// accepted them, and `sudo = "none"` removes a rule alfs-next wrote earlier.
/// The script contains no password hash.
/// @param accounts Validated settings.
/// @param password_file Absolute path of the `chpasswd -e` input inside the chroot.
/// @param pass `Users` leaves the sudo rules out.
/// @return Script text.
/// @throws None.
[[nodiscard]] std::string account_setup_script(const core::AccountSettings &accounts,
                                               std::string_view password_file,
                                               AccountPass pass = AccountPass::Final);

/// @brief Builds the `chpasswd -e` input: `root:<hash>` and `<user>:<hash>` lines.
/// @param accounts Validated settings.
/// @return One line per configured hash; empty when no hash is configured.
/// @throws None.
[[nodiscard]] std::string account_password_lines(const core::AccountSettings &accounts);

/// @brief Hashes every account setting for the build checkpoint.
/// @details A changed hash makes `build --resume` apply the accounts again.
/// @param accounts Settings.
/// @return Lowercase SHA-256 hex digest; empty when nothing is configured.
/// @throws std::runtime_error If OpenSSL cannot calculate the digest.
[[nodiscard]] std::string account_settings_hash(const core::AccountSettings &accounts);

/// @brief Writes the `chpasswd -e` input as a new mode-0600 file.
/// @details A leftover file from an interrupted run is replaced; symbolic links
/// are never followed.
/// @param path Host path of the file inside the target root.
/// @param contents Text from account_password_lines().
/// @throws std::runtime_error If the file cannot be created or written.
void write_account_password_file(const std::filesystem::path &path, std::string_view contents);

} // namespace alfs::runner
