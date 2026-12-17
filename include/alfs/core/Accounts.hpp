#pragma once

#include "alfs/core/BuildPlan.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief How much `sudo` a configured user gets.
enum class SudoAccess : std::uint8_t
{
    /// @brief No sudoers entry; an entry alfs-next wrote earlier is removed.
    None,
    /// @brief `ALL=(ALL:ALL) ALL`: sudo asks for the user's password.
    Password,
    /// @brief `ALL=(ALL:ALL) NOPASSWD: ALL`: sudo never asks.
    NoPassword,
};

/// @brief One `[[users]]` entry of `distro.toml`: a login account created on the target.
struct UserAccount
{
    /// @brief Login name (`[a-z_][a-z0-9_-]*`, at most 32 characters, not `root`).
    std::string name;
    /// @brief Supplementary groups; groups missing on the target are skipped with a warning.
    std::vector<std::string> groups;
    /// @brief Login shell, an absolute path.
    std::string shell = "/bin/bash";
    /// @brief crypt(3) hash (`$6$` SHA-512 or `$y$` yescrypt); empty leaves the account locked.
    std::string password_hash;
    /// @brief Sudo access written to `/etc/sudoers.d/<name>`.
    SudoAccess sudo = SudoAccess::None;
    /// @brief Whether the password must be changed at the first login (`chage -d 0`).
    bool expire_password = false;

    /// @brief Compares every field.
    /// @param other Account to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const UserAccount &other) const = default;
};

/// @brief The target's login accounts: the root password and the `[[users]]` entries.
struct AccountSettings
{
    /// @brief `[system].root_password_hash`; required by a base-system build
    ///        (`missing_root_password`), empty keeps an existing system's root password.
    std::string root_password_hash;
    /// @brief `[[users]]` entries in file order.
    std::vector<UserAccount> users;

    /// @brief Tells whether nothing is configured.
    /// @return True without a root password and without users.
    /// @throws None.
    [[nodiscard]] bool empty() const { return root_password_hash.empty() && users.empty(); }

    /// @brief Tells whether any user asks for sudo access.
    /// @return True when a user's `sudo` is not `none`.
    /// @throws None.
    [[nodiscard]] bool wants_sudo() const;

    /// @brief Compares every field.
    /// @param other Settings to compare with.
    /// @return True when all fields are equal.
    /// @throws None.
    bool operator==(const AccountSettings &other) const = default;
};

/// @brief Returns the configuration spelling of a sudo access level.
/// @param access Access level.
/// @return `none`, `password`, or `nopasswd`.
/// @throws None.
[[nodiscard]] std::string_view sudo_access_name(SudoAccess access);

/// @brief Parses the configuration spelling of a sudo access level.
/// @param text `none`, `password`, or `nopasswd`.
/// @return The level, or nothing for another text.
/// @throws None.
[[nodiscard]] std::optional<SudoAccess> parse_sudo_access(std::string_view text);

/// @brief Checks a user or group name for useradd/groupadd and sudoers.
/// @details Accepts `[a-z_][a-z0-9_-]*` of at most 32 characters, which never
/// needs shell quoting and is never ignored by sudo's `@includedir`.
/// @param name Name to check.
/// @return True when the name is usable.
/// @throws None.
[[nodiscard]] bool is_valid_account_name(std::string_view name);

/// @brief Checks a login shell path: absolute, without blanks, quotes, or control characters.
/// @param shell Path to check.
/// @return True when the path is usable.
/// @throws None.
[[nodiscard]] bool is_valid_login_shell(std::string_view shell);

/// @brief Checks a crypt(3) password hash for `chpasswd -e`.
/// @details Accepts SHA-512 (`$6$[rounds=N$]salt$` + 86 characters) and yescrypt
/// (`$y$params$salt$` + 43 characters) hashes made of the crypt alphabet
/// `./0-9A-Za-z`; plain text and other methods are rejected.
/// @param hash Hash to check.
/// @return True when the hash is usable.
/// @throws None.
[[nodiscard]] bool is_valid_password_hash(std::string_view hash);

/// @brief Checks every account setting.
/// @param accounts Settings to check.
/// @throws std::runtime_error Naming the first invalid or duplicated value.
void validate_account_settings(const AccountSettings &accounts);

/// @brief Hashes a password with SHA-512 crypt and a fresh random salt (libxcrypt).
/// @details SHA-512 (`$6$`) is used rather than yescrypt because every LFS
/// shadow/PAM setup verifies it. The password never leaves the process.
/// @param password Plain-text password; must not be empty.
/// @return `$6$...` hash.
/// @throws std::runtime_error If the password is empty or libxcrypt fails.
[[nodiscard]] std::string hash_password(std::string_view password);

/// @brief Tells why a build may not start without a root password.
/// @details A plan with base-system (LFS or MLFS) packages creates a new system,
/// whose root account otherwise has no usable password: the book leaves
/// `passwd root` to the reader. Such a build needs `[system].root_password_hash`.
/// @param plan Plan about to be built.
/// @param accounts Configured accounts.
/// @return The error text, or nothing when the build may start.
/// @throws None.
[[nodiscard]] std::optional<std::string> missing_root_password(const BuildPlan &plan,
                                                               const AccountSettings &accounts);

} // namespace alfs::core
