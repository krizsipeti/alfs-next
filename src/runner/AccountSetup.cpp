#include "alfs/runner/AccountSetup.hpp"

#include <openssl/evp.h>

#include <array>
#include <cerrno>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Shell helpers shared by every account script.
/// @return Function definitions for warnings, group filtering, and sudoers files.
/// @throws None.
std::string script_helpers()
{
    return R"alfs(set -e
_alfs_warn() { printf '[WARN] %s\n' "$*" >&2; }
_alfs_existing_groups() {
    local _alfs_user="$1" _alfs_list="" _alfs_group
    shift
    for _alfs_group in "$@"; do
        if getent group "$_alfs_group" >/dev/null 2>&1; then
            _alfs_list="${_alfs_list:+$_alfs_list,}$_alfs_group"
        else
            _alfs_warn "group $_alfs_group does not exist on the target; $_alfs_user is not added to it"
        fi
    done
    printf '%s' "$_alfs_list"
}
_alfs_user() {
    local _alfs_name="$1" _alfs_shell="$2" _alfs_groups
    shift 2
    _alfs_groups=$(_alfs_existing_groups "$_alfs_name" "$@")
    [ -x "$_alfs_shell" ] || _alfs_warn "shell $_alfs_shell of $_alfs_name is not installed on the target"
    if id -u "$_alfs_name" >/dev/null 2>&1; then
        usermod -s "$_alfs_shell" ${_alfs_groups:+-a -G "$_alfs_groups"} "$_alfs_name"
        echo "[ACCOUNTS] Updated user $_alfs_name"
    else
        useradd -m -s "$_alfs_shell" ${_alfs_groups:+-G "$_alfs_groups"} "$_alfs_name"
        echo "[ACCOUNTS] Created user $_alfs_name"
    fi
}
_alfs_sudoers() {
    local _alfs_file="$_alfs_sudoers_dir/$1" _alfs_tmp="$_alfs_sudoers_dir/.alfs-$1.tmp"
    install -d -m 0750 "$_alfs_sudoers_dir"
    printf '%s\n%s\n' "$_alfs_marker" "$2" > "$_alfs_tmp"
    chmod 0440 "$_alfs_tmp"
    if command -v visudo >/dev/null 2>&1; then
        if ! visudo -cf "$_alfs_tmp"; then
            rm -f "$_alfs_tmp"
            printf '[ERROR] visudo rejected the sudo rule of %s\n' "$1" >&2
            return 1
        fi
    else
        _alfs_warn "visudo is not installed; $_alfs_file is written unchecked"
    fi
    mv -f "$_alfs_tmp" "$_alfs_file"
    echo "[ACCOUNTS] Wrote $_alfs_file"
}
_alfs_drop_sudoers() {
    local _alfs_file="$_alfs_sudoers_dir/$1"
    if [ -f "$_alfs_file" ] && [ "$(head -n 1 "$_alfs_file")" = "$_alfs_marker" ]; then
        rm -f "$_alfs_file"
        echo "[ACCOUNTS] Removed $_alfs_file"
    fi
}
)alfs";
}

/// @brief Quotes a validated value for bash.
/// @param value Value without single quotes.
/// @return The value in single quotes.
/// @throws None.
std::string single_quoted(std::string_view value)
{
    return "'" + std::string(value) + "'";
}

/// @brief Returns the sudoers rule of a user.
/// @param user Account with sudo access.
/// @return `name ALL=(ALL:ALL) [NOPASSWD: ]ALL`.
/// @throws None.
std::string sudo_rule(const core::UserAccount &user)
{
    return user.name + " ALL=(ALL:ALL) " +
           (user.sudo == core::SudoAccess::NoPassword ? "NOPASSWD: ALL" : "ALL");
}
} // namespace

std::string account_setup_script(const core::AccountSettings &accounts,
                                 std::string_view password_file, AccountPass pass)
{
    std::string script = "_alfs_marker=" + single_quoted(kSudoersMarker) +
                         "\n_alfs_sudoers_dir='/etc/sudoers.d'\n" + script_helpers();
    for (const core::UserAccount &user : accounts.users)
    {
        script += "_alfs_user " + single_quoted(user.name) + " " + single_quoted(user.shell);
        for (const std::string &group : user.groups)
            script += " " + single_quoted(group);
        script += "\n";
    }
    if (!account_password_lines(accounts).empty())
    {
        script += "chpasswd -e < " + single_quoted(password_file) + "\n";
        script += "echo '[ACCOUNTS] Set the configured passwords'\n";
    }
    for (const core::UserAccount &user : accounts.users)
    {
        if (user.expire_password)
            script += "chage -d 0 " + single_quoted(user.name) + "\n";
        if (pass == AccountPass::Users)
            continue;
        if (user.sudo == core::SudoAccess::None)
            script += "_alfs_drop_sudoers " + single_quoted(user.name) + "\n";
        else
            script += "_alfs_sudoers " + single_quoted(user.name) + " " +
                      single_quoted(sudo_rule(user)) + "\n";
    }
    return script;
}

std::string account_password_lines(const core::AccountSettings &accounts)
{
    std::string lines;
    if (!accounts.root_password_hash.empty())
        lines += "root:" + accounts.root_password_hash + "\n";
    for (const core::UserAccount &user : accounts.users)
    {
        if (!user.password_hash.empty())
            lines += user.name + ":" + user.password_hash + "\n";
    }
    return lines;
}

std::string account_settings_hash(const core::AccountSettings &accounts)
{
    if (accounts.empty())
        return {};
    std::ostringstream canonical;
    canonical << "root\t" << accounts.root_password_hash << "\n";
    for (const core::UserAccount &user : accounts.users)
    {
        canonical << "user\t" << user.name << "\t" << user.shell << "\t" << user.password_hash
                  << "\t" << core::sudo_access_name(user.sudo) << "\t" << user.expire_password;
        for (const std::string &group : user.groups)
            canonical << "\t" << group;
        canonical << "\n";
    }
    const std::string text = canonical.str();
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_Digest(text.data(), text.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) !=
        1)
        throw std::runtime_error("Cannot calculate the account settings digest");
    std::ostringstream hex;
    for (unsigned int index = 0; index < digest_size; ++index)
        hex << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest.at(index));
    return hex.str();
}

void write_account_password_file(const std::filesystem::path &path, std::string_view contents)
{
    std::error_code ignored;
    std::filesystem::create_directories(path.parent_path(), ignored);
    std::filesystem::remove(path, ignored);
    const int descriptor =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0)
        throw std::runtime_error("Cannot create " + path.string() + ": " +
                                 std::generic_category().message(errno));
    std::size_t written = 0;
    while (written < contents.size())
    {
        const ssize_t result =
            ::write(descriptor, contents.data() + written, contents.size() - written);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0)
        {
            const std::string error = std::generic_category().message(errno);
            ::close(descriptor);
            std::filesystem::remove(path, ignored);
            throw std::runtime_error("Cannot write " + path.string() + ": " + error);
        }
        written += static_cast<std::size_t>(result);
    }
    if (::close(descriptor) != 0)
    {
        // The file holds password hashes: never leave a possibly incomplete one behind.
        const std::string error = std::generic_category().message(errno);
        std::filesystem::remove(path, ignored);
        throw std::runtime_error("Cannot write " + path.string() + ": " + error);
    }
}

} // namespace alfs::runner
