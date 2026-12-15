#include "alfs/tui/UserSettings.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::tui
{
namespace
{
/// @brief Splits comma- or blank-separated text into non-empty entries.
/// @param text Input text.
/// @return Entries in order.
/// @throws None.
std::vector<std::string> split_list(std::string_view text)
{
    std::vector<std::string> values;
    std::string current;
    for (const char ch : text)
    {
        if (ch == ',' || std::isspace(static_cast<unsigned char>(ch)) != 0)
        {
            if (!current.empty())
            {
                values.push_back(std::move(current));
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty())
    {
        values.push_back(std::move(current));
    }
    return values;
}
} // namespace

UserEdit user_edit_from(const core::UserAccount &account)
{
    UserEdit edit;
    edit.name = account.name;
    for (const std::string &group : account.groups)
    {
        edit.groups += (edit.groups.empty() ? "" : ", ") + group;
    }
    edit.shell = account.shell;
    edit.password_hash = account.password_hash;
    edit.sudo = std::string(core::sudo_access_name(account.sudo));
    edit.expire_password = account.expire_password ? "yes" : "no";
    return edit;
}

core::UserAccount user_account_from(const UserEdit &edit)
{
    core::UserAccount account;
    account.name = edit.name;
    account.groups = split_list(edit.groups);
    account.shell = edit.shell.empty() ? std::string("/bin/bash") : edit.shell;
    account.password_hash = edit.password_hash;
    account.sudo = core::parse_sudo_access(edit.sudo).value_or(core::SudoAccess::None);
    account.expire_password = edit.expire_password == "yes";
    return account;
}

core::AccountSettings edited_account_settings(std::string_view root_password_hash,
                                              const std::vector<UserEdit> &edits,
                                              std::string &error)
{
    core::AccountSettings accounts;
    accounts.root_password_hash = std::string(root_password_hash);
    for (const UserEdit &edit : edits)
    {
        accounts.users.push_back(user_account_from(edit));
    }
    error.clear();
    try
    {
        core::validate_account_settings(accounts);
    }
    catch (const std::runtime_error &problem)
    {
        error = std::string(problem.what()) + " (Settings -> Users & Passwords).";
    }
    return accounts;
}

std::string unused_user_name(const std::vector<UserEdit> &edits)
{
    std::set<std::string, std::less<>> taken;
    for (const UserEdit &edit : edits)
    {
        taken.insert(edit.name);
    }
    std::string name = "user";
    for (int suffix = 2; taken.contains(name); ++suffix)
    {
        name = "user" + std::to_string(suffix);
    }
    return name;
}

std::string describe_password_hash(std::string_view hash)
{
    if (hash.empty())
    {
        return {};
    }
    if (hash.starts_with("$6$"))
    {
        return "set (SHA-512)";
    }
    if (hash.starts_with("$y$"))
    {
        return "set (yescrypt)";
    }
    return "set";
}

ValueValidator account_name_validator()
{
    return [](std::string_view value) -> std::string
    {
        if (value == "root")
        {
            return "root is set with the root password row, not as a user.";
        }
        if (!core::is_valid_account_name(value))
        {
            return "Use lower-case letters, digits, _ and -, starting with a letter or _ "
                   "(at most 32).";
        }
        return {};
    };
}

ValueValidator group_list_validator()
{
    return [](std::string_view value) -> std::string
    {
        for (const std::string &group : split_list(value))
        {
            if (!core::is_valid_account_name(group))
            {
                return "'" + group + "' is not a valid group name.";
            }
        }
        return {};
    };
}

ValueValidator login_shell_validator()
{
    return [](std::string_view value) -> std::string
    {
        return core::is_valid_login_shell(value)
                   ? std::string()
                   : std::string("Use an absolute path without blanks or quotes, such as "
                                 "/bin/bash.");
    };
}

} // namespace alfs::tui
