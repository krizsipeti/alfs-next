#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/KernelVersion.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/SystemConfig.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "ConfigDetail.hpp"

namespace alfs::core
{

namespace
{
/// @brief Converts a list of strings to a TOML array.
/// @param values Strings.
/// @return Array with the same strings.
/// @throws None.
toml::array to_toml_array(const std::vector<std::string> &values)
{
    toml::array array;
    for (const std::string &value : values)
        array.push_back(value);
    return array;
}

/// @brief Converts the accounts to the `[[users]]` array of tables.
/// @param users Accounts to save.
/// @return Array with one table per user.
/// @throws None.
toml::array users_array(const std::vector<UserAccount> &users)
{
    toml::array array;
    for (const UserAccount &user : users)
    {
        toml::table entry{{"name", user.name},
                          {"groups", to_toml_array(user.groups)},
                          {"shell", user.shell},
                          {"sudo", std::string(sudo_access_name(user.sudo))},
                          {"expire_password", user.expire_password}};
        if (!user.password_hash.empty())
            entry.insert("password_hash", user.password_hash);
        array.push_back(std::move(entry));
    }
    return array;
}

/// @brief Builds the `[books]` table.
/// @param cfg Configuration to save.
/// @return Table with every book directory, repository, branch, the pinned
///         revisions that are set, and the custom file.
/// @throws None.
toml::table books_table(const DistroConfig &cfg)
{
    toml::table books{{"lfs_dir", cfg.lfs_dir},         {"mlfs_dir", cfg.mlfs_dir},
                      {"blfs_dir", cfg.blfs_dir},       {"glfs_dir", cfg.glfs_dir},
                      {"slfs_dir", cfg.slfs_dir},       {"lfs_repo", cfg.lfs_repo},
                      {"mlfs_repo", cfg.mlfs_repo},     {"blfs_repo", cfg.blfs_repo},
                      {"glfs_repo", cfg.glfs_repo},     {"slfs_repo", cfg.slfs_repo},
                      {"lfs_branch", cfg.lfs_branch},   {"blfs_branch", cfg.blfs_branch},
                      {"glfs_branch", cfg.glfs_branch}, {"slfs_branch", cfg.slfs_branch},
                      {"custom_file", cfg.custom_file}};
    if (!cfg.blfs_overlay.empty())
        books.insert("blfs_overlay", to_toml_array(cfg.blfs_overlay));
    for (const auto &[key, revision] : {std::pair{"lfs_revision", &cfg.lfs_revision},
                                        std::pair{"mlfs_revision", &cfg.mlfs_revision},
                                        std::pair{"blfs_revision", &cfg.blfs_revision},
                                        std::pair{"glfs_revision", &cfg.glfs_revision},
                                        std::pair{"slfs_revision", &cfg.slfs_revision}})
    {
        if (!revision->empty())
        {
            books.insert(key, *revision);
        }
    }
    return books;
}

/// @brief Builds the `[build]` table.
/// @param cfg Configuration to save.
/// @return Table with the test, source, download, output, and optimization settings.
/// @throws None.
toml::table build_table(const DistroConfig &cfg)
{
    return toml::table{{"test_level", cfg.test_level},
                       {"run_tests", cfg.run_tests},
                       {"cache_dir", cfg.cache_dir},
                       {"source_cache_dir", cfg.source_cache_dir},
                       {"download_retries", cfg.download_retries},
                       {"download_timeout", cfg.download_timeout},
                       {"adaptive_jobs", cfg.adaptive_jobs},
                       {"memory_reserve_mb", cfg.memory_reserve_mb},
                       {"build_tree_placement", cfg.build_tree_placement},
                       {"build_tree_dir", cfg.build_tree_dir},
                       {"keep_build_trees", to_toml_array(cfg.keep_build_trees)},
                       {"del_la_files", cfg.del_la_files},
                       {"strip", cfg.strip_binaries},
                       {"save_temp_system", cfg.save_temp_system},
                       {"temp_system_output", cfg.temp_system_output},
                       {"track_files", cfg.track_files},
                       {"track_method", cfg.track_method},
                       {"package_format", cfg.package_format},
                       {"package_dir", cfg.package_dir},
                       {"optimize_preset", cfg.optimize_preset},
                       {"cflags", cfg.cflags},
                       {"cxxflags", cfg.cxxflags},
                       {"ldflags", cfg.ldflags},
                       {"rustflags", cfg.rustflags}};
}

/// @brief Builds the `[system]` table.
/// @param cfg Configuration to save.
/// @return Table with the identity, locale, console, storage, and network settings, and
///         the root password hash when one is set.
/// @throws None.
toml::table system_table(const DistroConfig &cfg)
{
    toml::table table{{"hostname", cfg.hostname},
                      {"timezone", cfg.timezone},
                      {"locale", cfg.locale},
                      {"keymap", cfg.keymap},
                      {"paper_size", cfg.paper_size},
                      {"kernel_config", cfg.kernel_config},
                      {"kernel_version", cfg.kernel_version},
                      {"kernel_headers", cfg.kernel_headers},
                      {"locale_set", cfg.locale_set},
                      {"console_font", cfg.console_font},
                      {"console_loglevel", cfg.console_loglevel},
                      {"fstab_file", cfg.fstab_file},
                      {"root_device", cfg.root_device},
                      {"root_fstype", cfg.root_fstype},
                      {"network_mode", cfg.network_mode},
                      {"network_device", cfg.network_device},
                      {"ip_address", cfg.ip_address},
                      {"gateway", cfg.gateway},
                      {"dns_server", cfg.dns_server},
                      {"secondary_dns_server", cfg.secondary_dns_server},
                      {"domain_name", cfg.domain_name}};
    // Written only when on, so the plan input hash of older files stays the same.
    if (cfg.kernel_package_options)
        table.insert("kernel_package_options", true);
    if (!cfg.accounts.root_password_hash.empty())
        table.insert("root_password_hash", cfg.accounts.root_password_hash);
    return table;
}

/// @brief Builds the `[image]` table.
/// @param cfg Configuration to save.
/// @return Table with the disk image settings.
/// @throws None.
toml::table image_table(const DistroConfig &cfg)
{
    return toml::table{{"output", cfg.image_output},
                       {"format", cfg.image_format},
                       {"boot_mode", cfg.image_boot_mode},
                       {"size", cfg.image_size},
                       {"esp_size_mb", static_cast<std::int64_t>(cfg.image_esp_size_mb)},
                       {"generate_initramfs", cfg.image_generate_initramfs},
                       {"kernel_cmdline", cfg.image_kernel_cmdline}};
}

/// @brief Reads the process umask without changing it.
///
/// @details `umask(0)` followed by `umask(mask)` would briefly set a umask of
/// 0 for the whole process, and the menu runs other threads that create files
/// meanwhile. The kernel reports the umask in `/proc/self/status`.
///
/// @return The umask, or 022 when it cannot be read.
/// @throws None.
mode_t current_umask() noexcept
{
    try
    {
        std::ifstream status("/proc/self/status");
        std::string line;
        while (std::getline(status, line))
        {
            if (line.starts_with("Umask:"))
                return static_cast<mode_t>(std::stoul(line.substr(6), nullptr, 8) & 0777U);
        }
    }
    catch (...)
    {
        return 022; // Unreadable: the common default.
    }
    return 022;
}

/// @brief Replaces a configuration file with new text in one step.
///
/// @details The text goes to a temporary file next to the destination
/// (through a symbolic link, next to its target), is flushed to disk, and is
/// renamed over the old file, so a full disk or a crash leaves the old file
/// intact instead of a truncated one. A file holding password hashes gets mode
/// 0600; any other keeps the old file's mode, or 0666 less the umask when new.
///
/// @param path Destination file.
/// @param text Complete new contents.
/// @param secret Whether the text holds password hashes.
/// @throws std::runtime_error If any step fails; the old file is then unchanged.
void write_config_file_atomically(const std::string &path, std::string_view text, bool secret)
{
    std::filesystem::path destination(path);
    std::error_code error;
    if (std::filesystem::is_symlink(destination, error))
        destination = std::filesystem::weakly_canonical(destination);
    struct stat old_info{};
    const bool existed = ::stat(destination.c_str(), &old_info) == 0;
    mode_t mode = 0;
    if (secret)
        mode = 0600;
    else if (existed)
        mode = old_info.st_mode & 07777U;
    else
        mode = 0666U & ~current_umask();
    const std::filesystem::path directory =
        destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    std::string temporary =
        (directory / ("." + destination.filename().string() + ".XXXXXX")).string();
    const int descriptor = ::mkstemp(temporary.data());
    if (descriptor < 0)
        throw std::runtime_error("Cannot open config file for writing: " + path + ": " +
                                 errno_text(errno));
    const auto fail = [&](const std::string &what, int code)
    {
        ::close(descriptor);
        ::unlink(temporary.c_str());
        throw std::runtime_error(what + " " + path + ": " + errno_text(code));
    };
    // mkstemp creates the file with mode 0600, so nothing is exposed meanwhile.
    if (::fchmod(descriptor, mode) != 0)
        fail("Cannot set the mode of config file", errno);
    std::size_t written = 0;
    while (written < text.size())
    {
        const ssize_t count = ::write(descriptor, text.data() + written, text.size() - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            fail("Cannot write config file", count < 0 ? errno : EIO);
        written += static_cast<std::size_t>(count);
    }
    if (::fsync(descriptor) != 0)
        fail("Cannot flush config file", errno);
    if (::close(descriptor) != 0)
    {
        const int code = errno;
        ::unlink(temporary.c_str());
        throw std::runtime_error("Cannot write config file " + path + ": " + errno_text(code));
    }
    if (::rename(temporary.c_str(), destination.c_str()) != 0)
    {
        const int code = errno;
        ::unlink(temporary.c_str());
        throw std::runtime_error("Cannot replace config file " + path + ": " + errno_text(code));
    }
}
} // namespace

using namespace detail;

/// @brief Writes all current distribution settings and synchronizes the legacy test flag.
///
/// @details Replaced atomically; mode 0600 when `accounts` holds a password hash or
/// `[replaceables]` a package password.
///
/// @param path Destination path for the configuration file.
/// @throws std::runtime_error If the test level is invalid or the file cannot be written.
void DistroConfig::save_to_file(const std::string &path)
{
    const std::string text = to_toml();
    run_tests = test_level != "none";
    // Password hashes and plain-text package passwords from [replaceables].
    bool secret = !accounts.root_password_hash.empty();
    for (const auto &[placeholder, value] : replaceables)
        secret = secret || (is_password_placeholder(placeholder) && !value.empty());
    for (const UserAccount &user : accounts.users)
        secret = secret || !user.password_hash.empty();
    write_config_file_atomically(path, text, secret);
}

/// @brief Serializes the settings as the TOML text `save_to_file` writes.
///
/// @return TOML document; `run_tests` follows `test_level` in the output.
/// @throws std::runtime_error If the test level is invalid.
std::string DistroConfig::to_toml() const
{
    require_one_of(test_level, {"none", "critical", "all"},
                   "Invalid [build].test_level '" + test_level +
                       "': expected none, critical, or all");
    DistroConfig normalized = *this;
    normalized.run_tests = test_level != "none";

    toml::table root{{"distro", toml::table{{"name", name},
                                            {"profile", profile},
                                            {"target_arch", target_arch},
                                            {"init_system", init_system},
                                            {"jobs", jobs}}},
                     {"books", books_table(normalized)},
                     {"dependencies", toml::table{{"include_recommended", include_recommended},
                                                  {"include_optional", include_optional},
                                                  {"mta", mta}}},
                     {"build", build_table(normalized)},
                     {"system", system_table(normalized)},
                     {"image", image_table(normalized)},
                     {"selection", toml::table{{"packages", to_toml_array(selected_packages)}}}};

    if (!mirrors.empty())
    {
        toml::table mirror_table;
        for (const auto &[prefix, replacement] : mirrors)
        {
            if (prefix.empty())
                continue;
            mirror_table.insert(prefix, replacement);
        }
        root.insert("mirrors", std::move(mirror_table));
    }
    if (!accounts.users.empty())
        root.insert("users", users_array(accounts.users));
    if (!replaceables.empty())
    {
        toml::table replaceable_table;
        for (const auto &[placeholder, value] : replaceables)
            replaceable_table.insert(placeholder, value);
        root.insert("replaceables", std::move(replaceable_table));
    }
    // Only what differs from the alfs-next defaults, so a saved file follows newer defaults.
    if (firmware != FirmwareSettings{})
    {
        toml::table firmware_table;
        if (!firmware.revision.empty())
            firmware_table.insert("revision", firmware.revision);
        if (!firmware.intel_microcode_revision.empty())
            firmware_table.insert("intel_microcode_revision", firmware.intel_microcode_revision);
        if (!firmware.sha256.empty())
        {
            toml::table digest_table;
            for (const auto &[path, digest] : firmware.sha256)
                digest_table.insert(path, digest);
            firmware_table.insert("sha256", std::move(digest_table));
        }
        root.insert("firmware", std::move(firmware_table));
    }
    std::ostringstream out;
    out << root << "\n";
    return out.str();
}
} // namespace alfs::core
