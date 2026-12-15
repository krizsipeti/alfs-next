#pragma once

#include "alfs/core/Accounts.hpp"
#include "alfs/tui/ValueSetting.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{

/// @brief Text values of one `[[users]]` entry while the Users & Passwords page edits it.
struct UserEdit
{
    /// @brief Login name.
    std::string name;
    /// @brief Supplementary groups, comma separated.
    std::string groups;
    /// @brief Login shell.
    std::string shell = "/bin/bash";
    /// @brief crypt(3) hash; the page only ever stores a hash made by `core::hash_password`.
    std::string password_hash;
    /// @brief `none`, `password`, or `nopasswd`.
    std::string sudo = "none";
    /// @brief `yes` or `no`.
    std::string expire_password = "no";
};

/// @brief Converts a configured account to its editable text values.
/// @param account Account from `distro.toml`.
/// @return Text values.
/// @throws None.
[[nodiscard]] UserEdit user_edit_from(const core::UserAccount &account);

/// @brief Converts edited text values back to an account.
/// @param edit Text values; groups are split at commas and trimmed.
/// @return Account (not validated).
/// @throws None.
[[nodiscard]] core::UserAccount user_account_from(const UserEdit &edit);

/// @brief Builds and checks the account settings the page would save.
/// @param root_password_hash Edited root password hash.
/// @param edits Edited users in page order.
/// @param error Receives the first problem, or is cleared.
/// @return The settings; only meaningful when @p error is empty.
/// @throws None.
[[nodiscard]] core::AccountSettings edited_account_settings(std::string_view root_password_hash,
                                                            const std::vector<UserEdit> &edits,
                                                            std::string &error);

/// @brief Returns a login name no edited user has yet (`user`, `user2`, ...).
/// @param edits Edited users.
/// @return Unused name.
/// @throws None.
[[nodiscard]] std::string unused_user_name(const std::vector<UserEdit> &edits);

/// @brief Describes a stored password hash without showing it.
/// @param hash crypt(3) hash or empty.
/// @return `set (SHA-512)`, `set (yescrypt)`, or empty.
/// @throws None.
[[nodiscard]] std::string describe_password_hash(std::string_view hash);

/// @brief Validator for a login name (`core::is_valid_account_name`, not `root`).
/// @return Validator.
/// @throws None.
[[nodiscard]] ValueValidator account_name_validator();

/// @brief Validator for a comma-separated list of group names.
/// @return Validator.
/// @throws None.
[[nodiscard]] ValueValidator group_list_validator();

/// @brief Validator for a login shell path (`core::is_valid_login_shell`).
/// @return Validator.
/// @throws None.
[[nodiscard]] ValueValidator login_shell_validator();

} // namespace alfs::tui
