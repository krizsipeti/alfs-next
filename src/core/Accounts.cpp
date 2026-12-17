#include "alfs/core/Accounts.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <crypt.h>

namespace alfs::core
{
namespace
{
/// @brief Characters of the crypt(3) base-64 alphabet.
constexpr std::string_view kCryptAlphabet =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

/// @brief Length of the SHA-512 crypt checksum.
constexpr std::size_t kSha512ChecksumLength = 86;
/// @brief Length of the yescrypt checksum.
constexpr std::size_t kYescryptChecksumLength = 43;
/// @brief Longest SHA-512 crypt salt.
constexpr std::size_t kSha512MaxSalt = 16;
/// @brief Longest user or group name accepted.
constexpr std::size_t kMaxAccountName = 32;

/// @brief Tells whether a text is a non-empty run of crypt alphabet characters.
/// @param text Text to check.
/// @return True when every character is in `./0-9A-Za-z`.
/// @throws None.
bool is_crypt_text(std::string_view text)
{
    return !text.empty() && text.find_first_not_of(kCryptAlphabet) == std::string_view::npos;
}

/// @brief Splits a text at `$`.
/// @param text Text after the method prefix.
/// @return The fields.
/// @throws None.
std::vector<std::string_view> split_dollar(std::string_view text)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true)
    {
        const std::size_t end = text.find('$', start);
        fields.push_back(text.substr(start, end == std::string_view::npos ? end : end - start));
        if (end == std::string_view::npos)
            return fields;
        start = end + 1;
    }
}

/// @brief Checks the part of a SHA-512 crypt hash after `$6$`.
/// @param rest `[rounds=N$]salt$checksum`.
/// @return True when well formed.
/// @throws None.
bool is_sha512_hash(std::string_view rest)
{
    std::vector<std::string_view> fields = split_dollar(rest);
    if (fields.size() == 3 && fields.front().starts_with("rounds="))
    {
        const std::string_view rounds = fields.front().substr(7);
        if (rounds.empty() || rounds.size() > 9 ||
            !std::ranges::all_of(rounds, [](char ch) { return ch >= '0' && ch <= '9'; }))
            return false;
        fields.erase(fields.begin());
    }
    return fields.size() == 2 && is_crypt_text(fields[0]) && fields[0].size() <= kSha512MaxSalt &&
           is_crypt_text(fields[1]) && fields[1].size() == kSha512ChecksumLength;
}

/// @brief Checks the part of a yescrypt hash after `$y$`.
/// @param rest `params$salt$checksum`.
/// @return True when well formed.
/// @throws None.
bool is_yescrypt_hash(std::string_view rest)
{
    const std::vector<std::string_view> fields = split_dollar(rest);
    return fields.size() == 3 && is_crypt_text(fields[0]) && is_crypt_text(fields[1]) &&
           is_crypt_text(fields[2]) && fields[2].size() == kYescryptChecksumLength;
}

/// @brief Checks one `[[users]]` entry.
/// @param user Entry to check.
/// @throws std::runtime_error Naming the invalid value.
void validate_user(const UserAccount &user)
{
    const std::string where = "[[users]] '" + user.name + "'";
    if (!is_valid_account_name(user.name))
        throw std::runtime_error("Invalid [[users]] name '" + user.name +
                                 "': use lower-case letters, digits, _ and -, starting with a "
                                 "letter or _, at most 32 characters");
    if (user.name == "root")
        throw std::runtime_error("[[users]] cannot configure root; set "
                                 "[system].root_password_hash instead");
    for (const std::string &group : user.groups)
    {
        if (!is_valid_account_name(group))
        {
            std::string message = "Invalid group '";
            message.append(group).append("' in ").append(where);
            throw std::runtime_error(message);
        }
    }
    if (!is_valid_login_shell(user.shell))
        throw std::runtime_error("Invalid shell '" + user.shell + "' in " + where +
                                 ": expected an absolute path without blanks or quotes");
    if (!user.password_hash.empty() && !is_valid_password_hash(user.password_hash))
        throw std::runtime_error("Invalid password_hash in " + where +
                                 ": expected a SHA-512 ($6$) or yescrypt ($y$) crypt hash, "
                                 "never a plain-text password");
}
} // namespace

bool AccountSettings::wants_sudo() const
{
    return std::ranges::any_of(users, [](const UserAccount &user)
                               { return user.sudo != SudoAccess::None; });
}

std::string_view sudo_access_name(SudoAccess access)
{
    switch (access)
    {
    case SudoAccess::None:
        return "none";
    case SudoAccess::Password:
        return "password";
    case SudoAccess::NoPassword:
        return "nopasswd";
    }
    return "none";
}

std::optional<SudoAccess> parse_sudo_access(std::string_view text)
{
    for (const SudoAccess access : {SudoAccess::None, SudoAccess::Password, SudoAccess::NoPassword})
    {
        if (sudo_access_name(access) == text)
            return access;
    }
    return std::nullopt;
}

bool is_valid_account_name(std::string_view name)
{
    if (name.empty() || name.size() > kMaxAccountName)
        return false;
    const auto lower_or_underscore = [](char ch)
    {
        return (ch >= 'a' && ch <= 'z') || ch == '_';
    };
    return lower_or_underscore(name.front()) &&
           std::ranges::all_of(
               name, [&](char ch)
               { return lower_or_underscore(ch) || ch == '-' || (ch >= '0' && ch <= '9'); });
}

bool is_valid_login_shell(std::string_view shell)
{
    return shell.size() > 1 && shell.front() == '/' &&
           std::ranges::none_of(shell,
                                [](unsigned char ch)
                                {
                                    return ch <= ' ' || ch == 0x7f || ch == '\'' || ch == '"' ||
                                           ch == '\\' || ch == '$' || ch == '`' || ch == ':';
                                });
}

bool is_valid_password_hash(std::string_view hash)
{
    if (hash.starts_with("$6$"))
        return is_sha512_hash(hash.substr(3));
    if (hash.starts_with("$y$"))
        return is_yescrypt_hash(hash.substr(3));
    return false;
}

void validate_account_settings(const AccountSettings &accounts)
{
    if (!accounts.root_password_hash.empty() &&
        !is_valid_password_hash(accounts.root_password_hash))
        throw std::runtime_error("Invalid [system].root_password_hash: expected a SHA-512 ($6$) "
                                 "or yescrypt ($y$) crypt hash, never a plain-text password");
    std::set<std::string, std::less<>> names;
    for (const UserAccount &user : accounts.users)
    {
        validate_user(user);
        if (!names.insert(user.name).second)
            throw std::runtime_error("[[users]] '" + user.name + "' is listed twice");
    }
}

std::string hash_password(std::string_view password)
{
    if (password.empty())
        throw std::runtime_error("The password is empty");
    // crypt_r() reads a C string: everything after a NUL would be ignored silently.
    if (password.find('\0') != std::string_view::npos)
        throw std::runtime_error("The password contains a NUL character");
    std::array<char, CRYPT_GENSALT_OUTPUT_SIZE> setting{};
    // A null random-bytes pointer makes libxcrypt read the salt from the OS.
    if (crypt_gensalt_rn("$6$", 0, nullptr, 0, setting.data(), static_cast<int>(setting.size())) ==
        nullptr)
        throw std::runtime_error("Cannot create a password salt: " +
                                 std::generic_category().message(errno));
    // Both copies of the secret are wiped on every exit, an exception included.
    struct WipedString
    {
        std::string text;
        WipedString(const WipedString &) = delete;
        WipedString &operator=(const WipedString &) = delete;
        WipedString(WipedString &&) = delete;
        WipedString &operator=(WipedString &&) = delete;
        explicit WipedString(std::string_view value)
            : text(value)
        {
        }
        ~WipedString() { explicit_bzero(text.data(), text.size()); }
    };
    struct WipedCryptData
    {
        std::unique_ptr<crypt_data> data = std::make_unique<crypt_data>();
        WipedCryptData() = default;
        WipedCryptData(const WipedCryptData &) = delete;
        WipedCryptData &operator=(const WipedCryptData &) = delete;
        WipedCryptData(WipedCryptData &&) = delete;
        WipedCryptData &operator=(WipedCryptData &&) = delete;
        ~WipedCryptData() { explicit_bzero(data.get(), sizeof(crypt_data)); }
    };
    const WipedString plain(password);
    const WipedCryptData data;
    const char *hashed = crypt_r(plain.text.c_str(), setting.data(), data.data.get());
    std::string result =
        hashed != nullptr && hashed[0] == '$' ? std::string(hashed) : std::string();
    if (!is_valid_password_hash(result))
        throw std::runtime_error("libxcrypt could not hash the password");
    return result;
}

std::optional<std::string> missing_root_password(const BuildPlan &plan,
                                                 const AccountSettings &accounts)
{
    if (!accounts.root_password_hash.empty())
        return std::nullopt;
    const bool creates_system =
        std::ranges::any_of(plan.nodes,
                            [](const auto &entry)
                            {
                                return entry.second.book == BookSource::LFS ||
                                       entry.second.book == BookSource::MLFS;
                            });
    if (!creates_system)
        return std::nullopt;
    return std::string("The plan builds a new base system, but no root password is set: "
                       "set [system].root_password_hash in distro.toml (a hash from "
                       "`openssl passwd -6`, or Settings -> Users & Passwords in "
                       "`alfs-builder menu`).");
}

} // namespace alfs::core
