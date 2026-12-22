#include "alfs/core/Config.hpp"

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/KernelVersion.hpp"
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
/// @brief Reads an optional key, keeping the current value when it is missing.
/// @param table Table holding the key.
/// @param section Name of the table (`build`, `users`), for the error message.
/// @param key Key name.
/// @param destination Value to update.
/// @throws std::runtime_error If the key holds a value of another type (`jobs = "8"`,
///         `strip = "yes"`) or an integer out of the destination's range.
template <typename T>
void read_value(const toml::table &table, std::string_view section, const char *key, T &destination)
{
    const auto *node = table.get(key);
    if (node == nullptr)
        return;
    const auto invalid = [&](std::string_view expected)
    {
        return std::runtime_error("Invalid [" + std::string(section) + "]." + key + ": expected " +
                                  std::string(expected));
    };
    if constexpr (std::is_same_v<T, bool>)
    {
        const auto value = node->value_exact<bool>();
        if (!value)
            throw invalid("true or false");
        destination = *value;
    }
    else if constexpr (std::is_integral_v<T>)
    {
        const auto value = node->value_exact<std::int64_t>();
        if (!value || !std::in_range<T>(*value))
            throw invalid("an integer");
        destination = static_cast<T>(*value);
    }
    else if constexpr (std::is_floating_point_v<T>)
    {
        const auto value = node->value<double>();
        if (!value)
            throw invalid("a number");
        destination = static_cast<T>(*value);
    }
    else
    {
        const auto value = node->value_exact<std::string>();
        if (!value)
            throw invalid("a string");
        destination = *value;
    }
}

/// @brief Keys each table of distro.toml knows; anything else draws a warning.
/// @return Table name to its keys (`users` for the `[[users]]` entries).
/// @throws None.
const std::map<std::string, std::set<std::string>, std::less<>> &known_config_keys()
{
    static const std::map<std::string, std::set<std::string>, std::less<>> keys = {
        {"distro",
         {"name", "profile", "target_arch", "target_cpu", "cpu_preset_paths", "init_system",
          "jobs"}},
        {"books",
         {"lfs_dir",      "mlfs_dir",     "blfs_dir",      "glfs_dir",      "slfs_dir",
          "lfs_repo",     "mlfs_repo",    "blfs_repo",     "glfs_repo",     "slfs_repo",
          "lfs_branch",   "blfs_branch",  "glfs_branch",   "slfs_branch",   "custom_file",
          "blfs_overlay", "lfs_revision", "mlfs_revision", "blfs_revision", "glfs_revision",
          "slfs_revision"}},
        {"dependencies", {"include_recommended", "include_optional", "mta"}},
        {"build",
         {"run_tests",
          "test_level",
          "cache_dir",
          "source_cache_dir",
          "download_retries",
          "download_timeout",
          "adaptive_jobs",
          "memory_reserve_mb",
          "build_tree_placement",
          "build_tree_dir",
          "keep_build_trees",
          "del_la_files",
          "strip",
          "save_temp_system",
          "temp_system_output",
          "track_files",
          "track_method",
          "package_format",
          "package_dir",
          "optimize_preset",
          "cflags",
          "cxxflags",
          "ldflags",
          "rustflags"}},
        {"system",
         {"hostname",
          "timezone",
          "locale",
          "keymap",
          "paper_size",
          "kernel_config",
          "kernel_package_options",
          "locale_set",
          "fstab_file",
          "root_device",
          "root_fstype",
          "kernel_version",
          "kernel_headers",
          "console_font",
          "console_loglevel",
          "network_device",
          "ip_address",
          "gateway",
          "dns_server",
          "secondary_dns_server",
          "domain_name",
          "network_mode",
          "root_password_hash"}},
        {"users", {"name", "groups", "password_hash", "shell", "sudo", "expire_password"}},
        {"image",
         {"boot_mode", "esp_size_mb", "format", "generate_initramfs", "kernel_cmdline", "output",
          "size"}},
        {"selection", {"packages"}},
        {"firmware", {"revision", "intel_microcode_revision", "sha256"}},
    };
    return keys;
}

/// @brief Lists the keys and tables of distro.toml this version does not read.
/// @details An unknown key is usually a typo (`strip_binaries` for `strip`) or a
/// setting of another version, so it is reported but does not stop the load.
/// @param document Parsed file.
/// @return One warning per unknown table or key.
/// @throws None.
std::vector<std::string> unknown_config_keys(const toml::table &document)
{
    std::vector<std::string> warnings;
    const auto &known = known_config_keys();
    const auto check_table =
        [&](const toml::table &table, std::string_view name, const std::set<std::string> &keys)
    {
        for (const auto &[key, node] : table)
        {
            static_cast<void>(node);
            if (!keys.contains(std::string(key.str())))
                warnings.push_back("Unknown key [" + std::string(name) + "]." +
                                   std::string(key.str()) + " in distro.toml is ignored");
        }
    };
    for (const auto &[key, node] : document)
    {
        const std::string name(key.str());
        if (name == "mirrors" || name == "replaceables")
            continue; // free-form tables
        const auto found = known.find(name);
        if (found == known.end())
        {
            warnings.push_back("Unknown table [" + name + "] in distro.toml is ignored");
            continue;
        }
        if (const auto *table = node.as_table())
            check_table(*table, name, found->second);
        else if (const auto *array = node.as_array(); array != nullptr && name == "users")
        {
            for (const auto &entry : *array)
                if (const auto *user = entry.as_table())
                    check_table(*user, "[users]", found->second);
        }
    }
    return warnings;
}

/// @brief Reads an optional array of strings, skipping empty and non-string entries.
/// @param table Table holding the key.
/// @param key Array key.
/// @param section Name of the table, for the error message.
/// @return The strings, or an empty list when the key is missing.
/// @throws std::runtime_error If the key is present but is not an array.
std::vector<std::string> read_string_list(const toml::table &table, const char *key,
                                          std::string_view section = "build")
{
    std::vector<std::string> values;
    const auto *node = table.get(key);
    if (node == nullptr)
        return values;
    const auto *array = node->as_array();
    if (array == nullptr)
        throw std::runtime_error("Invalid [" + std::string(section) + "]." + key +
                                 ": expected an array of strings");
    for (const auto &element : *array)
    {
        if (const auto value = element.value<std::string>(); value && !value->empty())
            values.push_back(*value);
    }
    return values;
}

/// @brief Reads the `[distro]` table.
/// @param distro `[distro]` table.
/// @param cfg Configuration to fill.
/// @return True when the table names a profile.
/// @throws std::runtime_error If a value has the wrong type, `jobs` is out of range, or
///         `target_cpu` is not spelled like a CPU preset ID.
bool load_distro(const toml::table &distro, DistroConfig &cfg)
{
    read_value(distro, "distro", "name", cfg.name);
    read_value(distro, "distro", "profile", cfg.profile);
    read_value(distro, "distro", "target_arch", cfg.target_arch);
    read_value(distro, "distro", "target_cpu", cfg.target_cpu);
    if (!cfg.target_cpu.empty() && !is_valid_cpu_preset_id(cfg.target_cpu))
        throw std::runtime_error("Invalid [distro].target_cpu '" + cfg.target_cpu +
                                 "': expected a CPU preset ID (lowercase letters, digits, '.', "
                                 "'_', '-')");
    cfg.cpu_preset_paths = read_string_list(distro, "cpu_preset_paths", "distro");
    read_value(distro, "distro", "init_system", cfg.init_system);
    read_value(distro, "distro", "jobs", cfg.jobs);
    if (cfg.jobs < 1 || cfg.jobs > 4096)
        throw std::runtime_error("Invalid [distro].jobs " + std::to_string(cfg.jobs) +
                                 ": expected 1 to 4096");
    return distro.get("profile") != nullptr;
}

} // namespace

namespace detail
{
void require_one_of(const std::string &value, std::initializer_list<std::string_view> allowed,
                    const std::string &message)
{
    if (std::ranges::find(allowed, value) == allowed.end())
        throw std::runtime_error(message);
}
} // namespace detail

using namespace detail;

bool is_valid_book_revision(std::string_view revision)
{
    if (revision.starts_with('-') || revision.starts_with('/') ||
        revision.find("..") != std::string_view::npos)
    {
        return false;
    }
    return std::ranges::all_of(
        revision,
        [](char character)
        {
            return std::isalnum(static_cast<unsigned char>(character)) != 0 ||
                   std::string_view("._/+-").find(character) != std::string_view::npos;
        });
}

namespace
{
/// @brief Reads the `[books]` table.
/// @param books `[books]` table.
/// @param cfg Configuration to fill.
/// @throws std::runtime_error If a pinned revision or branch is not a valid name, or a
///         repository starts with `-`.
void load_books(const toml::table &books, DistroConfig &cfg)
{
    read_value(books, "books", "lfs_dir", cfg.lfs_dir);
    read_value(books, "books", "mlfs_dir", cfg.mlfs_dir);
    read_value(books, "books", "blfs_dir", cfg.blfs_dir);
    read_value(books, "books", "glfs_dir", cfg.glfs_dir);
    read_value(books, "books", "slfs_dir", cfg.slfs_dir);
    for (const auto &[key, repo] :
         {std::pair{"lfs_repo", &cfg.lfs_repo}, std::pair{"mlfs_repo", &cfg.mlfs_repo},
          std::pair{"blfs_repo", &cfg.blfs_repo}, std::pair{"glfs_repo", &cfg.glfs_repo},
          std::pair{"slfs_repo", &cfg.slfs_repo}})
    {
        read_value(books, "books", key, *repo);
        // Git would read a leading '-' as an option (--upload-pack=...).
        if (repo->starts_with('-'))
            throw std::runtime_error(std::string("[books].") + key + " '" + *repo +
                                     "' is not a repository URL or path.");
    }
    for (const auto &[key, branch] :
         {std::pair{"lfs_branch", &cfg.lfs_branch}, std::pair{"blfs_branch", &cfg.blfs_branch},
          std::pair{"glfs_branch", &cfg.glfs_branch}, std::pair{"slfs_branch", &cfg.slfs_branch}})
    {
        read_value(books, "books", key, *branch);
        if (!is_valid_book_revision(*branch))
            throw std::runtime_error(std::string("[books].") + key + " '" + *branch +
                                     "' is not a branch name.");
    }
    read_value(books, "books", "custom_file", cfg.custom_file);
    cfg.blfs_overlay = read_string_list(books, "blfs_overlay", "books");
    for (const auto &[key, revision] : {std::pair{"lfs_revision", &cfg.lfs_revision},
                                        std::pair{"mlfs_revision", &cfg.mlfs_revision},
                                        std::pair{"blfs_revision", &cfg.blfs_revision},
                                        std::pair{"glfs_revision", &cfg.glfs_revision},
                                        std::pair{"slfs_revision", &cfg.slfs_revision}})
    {
        read_value(books, "books", key, *revision);
        if (!is_valid_book_revision(*revision))
        {
            throw std::runtime_error(std::string("[books].") + key + " '" + *revision +
                                     "' is not a commit, tag, or branch name.");
        }
    }
}

/// @brief Reads the `[build]` test level, deriving it from the legacy `run_tests` flag.
/// @param build `[build]` table.
/// @param cfg Configuration to fill; `run_tests` follows the test level.
/// @throws std::runtime_error If the test level is not a string or not none/critical/all.
void load_test_level(const toml::table &build, DistroConfig &cfg)
{
    read_value(build, "build", "run_tests", cfg.run_tests);
    if (const auto *node = build.get("test_level"))
    {
        const auto test_level = node->value<std::string>();
        if (!test_level)
            throw std::runtime_error("Invalid [build].test_level: expected a string value");
        cfg.test_level = *test_level;
    }
    else if (cfg.run_tests)
    {
        cfg.test_level = "all";
    }
    require_one_of(cfg.test_level, {"none", "critical", "all"},
                   "Invalid [build].test_level '" + cfg.test_level +
                       "': expected none, critical, or all");
    cfg.run_tests = cfg.test_level != "none";
}

/// @brief Reads the `[build]` table.
/// @param build `[build]` table.
/// @param cfg Configuration to fill.
/// @throws std::runtime_error If a value is out of range or not an accepted choice.
void load_build(const toml::table &build, DistroConfig &cfg)
{
    load_test_level(build, cfg);
    read_value(build, "build", "cache_dir", cfg.cache_dir);
    read_value(build, "build", "source_cache_dir", cfg.source_cache_dir);
    read_value(build, "build", "download_retries", cfg.download_retries);
    if (cfg.download_retries < 0 || cfg.download_retries > 20)
        throw std::runtime_error("Invalid [build].download_retries " +
                                 std::to_string(cfg.download_retries) + ": expected 0 to 20");
    read_value(build, "build", "download_timeout", cfg.download_timeout);
    if (cfg.download_timeout < 1 || cfg.download_timeout > 600)
        throw std::runtime_error("Invalid [build].download_timeout " +
                                 std::to_string(cfg.download_timeout) +
                                 ": expected 1 to 600 seconds");
    read_value(build, "build", "adaptive_jobs", cfg.adaptive_jobs);
    read_value(build, "build", "memory_reserve_mb", cfg.memory_reserve_mb);
    if (cfg.memory_reserve_mb < 0 || cfg.memory_reserve_mb > 1048576)
        throw std::runtime_error("Invalid [build].memory_reserve_mb " +
                                 std::to_string(cfg.memory_reserve_mb) +
                                 ": expected 0 to 1048576 MiB");
    read_value(build, "build", "build_tree_placement", cfg.build_tree_placement);
    if (cfg.build_tree_placement != "sources" && cfg.build_tree_placement != "auto" &&
        cfg.build_tree_placement != "ram" && cfg.build_tree_placement != "disk")
        throw std::runtime_error("Invalid [build].build_tree_placement '" +
                                 cfg.build_tree_placement +
                                 "': expected sources, auto, ram, or disk");
    read_value(build, "build", "build_tree_dir", cfg.build_tree_dir);
    cfg.keep_build_trees = read_string_list(build, "keep_build_trees");
    read_value(build, "build", "del_la_files", cfg.del_la_files);
    read_value(build, "build", "strip", cfg.strip_binaries);
    read_value(build, "build", "save_temp_system", cfg.save_temp_system);
    read_value(build, "build", "temp_system_output", cfg.temp_system_output);
    read_value(build, "build", "track_files", cfg.track_files);
    read_value(build, "build", "track_method", cfg.track_method);
    require_one_of(cfg.track_method, {"auto", "overlay", "snapshot"},
                   "Invalid [build].track_method '" + cfg.track_method +
                       "'; expected auto, overlay, or snapshot.");
    read_value(build, "build", "package_format", cfg.package_format);
    read_value(build, "build", "package_dir", cfg.package_dir);
    require_one_of(cfg.package_format, {"none", "tar.zst", "deb", "pacman"},
                   "Invalid [build].package_format '" + cfg.package_format +
                       "': expected none, tar.zst, deb, or pacman");
    read_value(build, "build", "optimize_preset", cfg.optimize_preset);
    read_value(build, "build", "cflags", cfg.cflags);
    read_value(build, "build", "cxxflags", cfg.cxxflags);
    read_value(build, "build", "ldflags", cfg.ldflags);
    read_value(build, "build", "rustflags", cfg.rustflags);
}

/// @brief Reads the `[mirrors]` table, skipping empty prefixes and non-string values.
/// @param mirrors `[mirrors]` table.
/// @param cfg Configuration to fill; earlier mirrors are replaced.
/// @throws None.
void load_mirrors(const toml::table &mirrors, DistroConfig &cfg)
{
    cfg.mirrors.clear();
    for (const auto &[prefix, node] : mirrors)
    {
        if (const auto target = node.value<std::string>(); target && !prefix.str().empty())
            cfg.mirrors.insert_or_assign(std::string(prefix.str()), *target);
    }
}

/// @brief Reads the `[replaceables]` table of book placeholder values.
/// @param replaceables `[replaceables]` table.
/// @param cfg Configuration to fill; earlier values are replaced.
/// @throws std::runtime_error If a key is not written as `<name>`, a value is not a
///         string, or a value contains a control character such as a newline.
void load_replaceables(const toml::table &replaceables, DistroConfig &cfg)
{
    cfg.replaceables.clear();
    for (const auto &[key_node, node] : replaceables)
    {
        const std::string key(key_node.str());
        if (key.size() < 3 || key.front() != '<' || key.back() != '>')
            throw std::runtime_error("Invalid [replaceables] key '" + key +
                                     "': write the book placeholder as <name>");
        const auto value = node.value<std::string>();
        if (!value)
            throw std::runtime_error("Invalid [replaceables] value for '" + key +
                                     "': expected a string");
        if (std::ranges::any_of(*value, [](unsigned char ch) { return std::iscntrl(ch) != 0; }))
            throw std::runtime_error("Invalid [replaceables] value for '" + key +
                                     "': control characters such as newlines are not allowed");
        cfg.replaceables.insert_or_assign(key, *value);
    }
}

/// @brief Reads the `[firmware]` table: release tags and expected digests.
/// @param firmware `[firmware]` table.
/// @param cfg Configuration to fill.
/// @throws std::runtime_error If a tag or digest is malformed.
void load_firmware(const toml::table &firmware, DistroConfig &cfg)
{
    read_value(firmware, "firmware", "revision", cfg.firmware.revision);
    read_value(firmware, "firmware", "intel_microcode_revision",
               cfg.firmware.intel_microcode_revision);
    for (const auto &[key, tag] :
         {std::pair{"revision", &cfg.firmware.revision},
          std::pair{"intel_microcode_revision", &cfg.firmware.intel_microcode_revision}})
    {
        if (!tag->empty() && !is_valid_firmware_revision(*tag))
            throw std::runtime_error(std::string("Invalid [firmware].") + key + " '" + *tag +
                                     "': use a release tag of letters, digits, '.', '_', and '-'");
    }
    cfg.firmware.sha256.clear();
    const toml::node *digests = firmware.get("sha256");
    if (digests == nullptr)
        return;
    const auto *table = digests->as_table();
    if (table == nullptr)
        throw std::runtime_error("Invalid [firmware].sha256: expected a table");
    for (const auto &[path, node] : *table)
    {
        const auto digest = node.value<std::string>();
        if (!digest || !is_sha256_hex(*digest))
            throw std::runtime_error("Invalid [firmware.sha256] value for '" +
                                     std::string(path.str()) + "': expected 64 hexadecimal digits");
        std::string lower = *digest;
        std::ranges::transform(lower, lower.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::tolower(ch)); });
        cfg.firmware.sha256.insert_or_assign(std::string(path.str()), std::move(lower));
    }
}

/// @brief Reads the identity, locale, kernel, and root filesystem keys of `[system]`.
/// @param system `[system]` table.
/// @param cfg Configuration to fill, including the `_configured` flags.
/// @throws std::runtime_error If the locale set, the kernel version, or the kernel
///         headers choice is not accepted.
void load_system_identity(const toml::table &system, DistroConfig &cfg)
{
    cfg.hostname_configured = system.get("hostname") != nullptr;
    cfg.timezone_configured = system.get("timezone") != nullptr;
    cfg.locale_configured = system.get("locale") != nullptr;
    cfg.keymap_configured = system.get("keymap") != nullptr;
    cfg.kernel_config_configured = system.get("kernel_config") != nullptr;
    cfg.fstab_file_configured = system.get("fstab_file") != nullptr;
    cfg.root_device_configured = system.get("root_device") != nullptr;
    cfg.root_fstype_configured = system.get("root_fstype") != nullptr;
    read_value(system, "system", "hostname", cfg.hostname);
    read_value(system, "system", "timezone", cfg.timezone);
    read_value(system, "system", "locale", cfg.locale);
    read_value(system, "system", "keymap", cfg.keymap);
    read_value(system, "system", "paper_size", cfg.paper_size);
    read_value(system, "system", "kernel_config", cfg.kernel_config);
    read_value(system, "system", "kernel_package_options", cfg.kernel_package_options);
    read_value(system, "system", "locale_set", cfg.locale_set);
    require_one_of(cfg.locale_set, {"full", "minimal"},
                   "Invalid [system].locale_set '" + cfg.locale_set +
                       "': expected full or minimal");
    read_value(system, "system", "fstab_file", cfg.fstab_file);
    read_value(system, "system", "root_device", cfg.root_device);
    read_value(system, "system", "root_fstype", cfg.root_fstype);
    read_value(system, "system", "kernel_version", cfg.kernel_version);
    if (!is_valid_kernel_request(cfg.kernel_version))
        throw std::runtime_error("Invalid [system].kernel_version '" + cfg.kernel_version +
                                 "': expected book, latest, latest-lts, or a version such as "
                                 "6.18 or 6.18.2");
    read_value(system, "system", "kernel_headers", cfg.kernel_headers);
    require_one_of(cfg.kernel_headers, {"same", "book"},
                   "Invalid [system].kernel_headers '" + cfg.kernel_headers +
                       "': expected same or book");
}

/// @brief Reads the console font and log level keys of `[system]`.
/// @param system `[system]` table.
/// @param cfg Configuration to fill, including the `_configured` flags.
/// @throws std::runtime_error If the font has unsafe characters or the level is not 0 to 8.
void load_system_console(const toml::table &system, DistroConfig &cfg)
{
    cfg.console_font_configured = system.get("console_font") != nullptr;
    cfg.console_loglevel_configured = system.get("console_loglevel") != nullptr;
    read_value(system, "system", "console_font", cfg.console_font);
    if (std::ranges::any_of(cfg.console_font,
                            [](unsigned char ch)
                            {
                                return !std::isalnum(ch) && ch != '.' && ch != '_' && ch != '-' &&
                                       ch != '+' && ch != '/';
                            }))
        throw std::runtime_error("Invalid [system].console_font '" + cfg.console_font +
                                 "': use only letters, digits, and . _ - + /");
    read_value(system, "system", "console_loglevel", cfg.console_loglevel);
    if (cfg.console_loglevel < 0 || cfg.console_loglevel > 8)
        throw std::runtime_error("Invalid [system].console_loglevel " +
                                 std::to_string(cfg.console_loglevel) +
                                 ": expected 1 to 8, or 0 for the kernel default");
}

/// @brief Reads the network keys of `[system]`.
///
/// @details Without `network_mode`, an `ip_address` selects the static mode,
/// so configurations written before the mode existed keep their meaning.
///
/// @param system `[system]` table.
/// @param cfg Configuration to fill, including the `_configured` flags.
/// @throws std::runtime_error If the mode is unknown or static has no address.
void load_system_network(const toml::table &system, DistroConfig &cfg)
{
    cfg.network_device_configured = system.get("network_device") != nullptr;
    cfg.ip_address_configured = system.get("ip_address") != nullptr;
    cfg.gateway_configured = system.get("gateway") != nullptr;
    cfg.dns_server_configured = system.get("dns_server") != nullptr;
    cfg.secondary_dns_server_configured = system.get("secondary_dns_server") != nullptr;
    cfg.domain_name_configured = system.get("domain_name") != nullptr;
    read_value(system, "system", "network_device", cfg.network_device);
    read_value(system, "system", "ip_address", cfg.ip_address);
    read_value(system, "system", "gateway", cfg.gateway);
    read_value(system, "system", "dns_server", cfg.dns_server);
    read_value(system, "system", "secondary_dns_server", cfg.secondary_dns_server);
    read_value(system, "system", "domain_name", cfg.domain_name);
    if (system.get("network_mode") != nullptr)
    {
        read_value(system, "system", "network_mode", cfg.network_mode);
        cfg.network_mode_configured = true;
    }
    else if (!cfg.ip_address.empty())
    {
        cfg.network_mode = "static";
        cfg.network_mode_configured = true;
    }
    require_one_of(cfg.network_mode, {"none", "dhcp", "static"},
                   "Invalid [system].network_mode '" + cfg.network_mode +
                       "': expected none, dhcp, or static");
    if (cfg.network_mode == "static" && cfg.ip_address.empty())
        throw std::runtime_error("[system].network_mode \"static\" needs an ip_address");
}

/// @brief Reads a `[[users]]` entry's `groups` array.
/// @param entry `[[users]]` table.
/// @param user Account to fill.
/// @throws std::runtime_error If `groups` is not an array of strings.
void load_user_groups(const toml::table &entry, UserAccount &user)
{
    const auto *node = entry.get("groups");
    if (node == nullptr)
        return;
    const auto *array = node->as_array();
    if (array == nullptr)
        throw std::runtime_error("Invalid [[users]] groups of '" + user.name +
                                 "': expected an array of strings");
    for (const auto &element : *array)
    {
        const auto group = element.value<std::string>();
        if (!group)
            throw std::runtime_error("Invalid [[users]] groups of '" + user.name +
                                     "': expected an array of strings");
        user.groups.push_back(*group);
    }
}

/// @brief Reads the `[[users]]` array of tables.
/// @param users `[[users]]` array.
/// @param cfg Configuration to fill; earlier users are replaced.
/// @throws std::runtime_error If an entry is not a table, has no name, or has an
///         unknown `sudo` value (the values themselves are checked later).
void load_users(const toml::array &users, DistroConfig &cfg)
{
    cfg.accounts.users.clear();
    for (const auto &element : users)
    {
        const auto *entry = element.as_table();
        if (entry == nullptr)
            throw std::runtime_error("Invalid [[users]] entry: expected a table");
        UserAccount user;
        read_value(*entry, "users", "name", user.name);
        if (user.name.empty())
            throw std::runtime_error("A [[users]] entry has no name");
        load_user_groups(*entry, user);
        read_value(*entry, "users", "shell", user.shell);
        read_value(*entry, "users", "password_hash", user.password_hash);
        read_value(*entry, "users", "expire_password", user.expire_password);
        std::string sudo(sudo_access_name(user.sudo));
        read_value(*entry, "users", "sudo", sudo);
        const std::optional<SudoAccess> access = parse_sudo_access(sudo);
        if (!access)
            throw std::runtime_error("Invalid [[users]] sudo '" + sudo + "' of '" + user.name +
                                     "': expected none, password, or nopasswd");
        user.sudo = *access;
        cfg.accounts.users.push_back(std::move(user));
    }
}

/// @brief Reads the `[image]` table.
/// @param image `[image]` table.
/// @param cfg Configuration to fill.
/// @throws std::runtime_error If the format or the boot mode is unknown.
void load_image(const toml::table &image, DistroConfig &cfg)
{
    read_value(image, "image", "output", cfg.image_output);
    read_value(image, "image", "format", cfg.image_format);
    read_value(image, "image", "boot_mode", cfg.image_boot_mode);
    read_value(image, "image", "size", cfg.image_size);
    read_value(image, "image", "esp_size_mb", cfg.image_esp_size_mb);
    read_value(image, "image", "generate_initramfs", cfg.image_generate_initramfs);
    read_value(image, "image", "kernel_cmdline", cfg.image_kernel_cmdline);
    require_one_of(cfg.image_format, {"raw", "qcow2"}, "Image format must be raw or qcow2.");
    require_one_of(cfg.image_boot_mode, {"hybrid", "uefi", "bios"},
                   "Image boot mode must be hybrid, uefi, or bios.");
}

/// @brief Reads the `[selection].packages` array, skipping non-string entries.
/// @param packages Package array.
/// @param cfg Configuration to fill; earlier selections are replaced.
/// @throws None.
void load_selection(const toml::array &packages, DistroConfig &cfg)
{
    cfg.selected_packages.clear();
    for (const auto &element : packages)
    {
        if (auto value = element.value<std::string>())
            cfg.selected_packages.push_back(*value);
    }
}

} // namespace

/// @brief Parses TOML settings and records explicitly supplied system fields.
///
/// @details A configuration without a `profile` that selects GLFS packages
/// uses the `glfs` profile.
///
/// @param path Path to the TOML configuration file.
/// @return Parsed settings and explicit-field metadata.
/// @throws std::runtime_error If TOML parsing fails or a value is invalid.
DistroConfig DistroConfig::load_from_file(const std::string &path)
{
    DistroConfig cfg;
    const auto tbl = toml::parse_file(path);
    cfg.load_warnings = unknown_config_keys(tbl);
    cfg.config_dir = std::filesystem::path(path).parent_path().string();
    bool profile_configured = false;
    if (const auto *distro = tbl["distro"].as_table())
        profile_configured = load_distro(*distro, cfg);
    if (const auto *books = tbl["books"].as_table())
        load_books(*books, cfg);
    if (const auto *deps = tbl["dependencies"].as_table())
    {
        read_value(*deps, "dependencies", "include_recommended", cfg.include_recommended);
        read_value(*deps, "dependencies", "include_optional", cfg.include_optional);
        read_value(*deps, "dependencies", "mta", cfg.mta);
    }
    if (const auto *build = tbl["build"].as_table())
        load_build(*build, cfg);
    if (const auto *mirrors = tbl["mirrors"].as_table())
        load_mirrors(*mirrors, cfg);
    if (const auto *replaceables = tbl["replaceables"].as_table())
        load_replaceables(*replaceables, cfg);
    if (const auto *firmware = tbl["firmware"].as_table())
        load_firmware(*firmware, cfg);
    if (const auto *system = tbl["system"].as_table())
    {
        load_system_identity(*system, cfg);
        load_system_console(*system, cfg);
        load_system_network(*system, cfg);
        read_value(*system, "system", "root_password_hash", cfg.accounts.root_password_hash);
    }
    if (const auto *users = tbl["users"].as_array())
        load_users(*users, cfg);
    validate_account_settings(cfg.accounts);
    if (const auto *image = tbl["image"].as_table())
        load_image(*image, cfg);
    if (const auto *packages = tbl["selection"]["packages"].as_array())
        load_selection(*packages, cfg);

    if (!profile_configured &&
        std::ranges::any_of(cfg.selected_packages, [](const std::string &package)
                            { return package.starts_with("glfs:"); }))
    {
        cfg.profile = "glfs";
    }
    return cfg;
}

/// @brief Copies only explicitly configured system values onto a build plan.
///
/// @param system System settings stored in the loaded build plan.
void DistroConfig::apply_system_overrides(SystemConfig &system) const
{
    if (hostname_configured)
        system.hostname = hostname;
    if (timezone_configured)
        system.timezone = timezone;
    if (locale_configured)
        system.locale = locale;
    if (keymap_configured)
        system.keymap = keymap;
    if (kernel_config_configured)
        system.kernel_config = kernel_config;
    if (root_device_configured)
        system.root_device = root_device;
    if (root_fstype_configured)
        system.root_fstype = root_fstype;
    if (network_mode_configured)
        system.network_mode = network_mode;
    if (network_device_configured)
        system.network_device = network_device;
    if (ip_address_configured)
        system.ip_address = ip_address;
    if (gateway_configured)
        system.gateway = gateway;
    if (dns_server_configured)
        system.dns_server = dns_server;
    if (secondary_dns_server_configured)
        system.secondary_dns_server = secondary_dns_server;
    if (console_font_configured)
        system.console_font = console_font;
    if (console_loglevel_configured)
        system.console_loglevel = console_loglevel;
    if (fstab_file_configured)
        system.fstab_file = fstab_file;
    if (domain_name_configured)
        system.domain_name = domain_name;
}

std::optional<OptimizationFlags> builtin_optimization_flags(std::string_view preset)
{
    if (preset == "none")
    {
        return OptimizationFlags{};
    }
    if (preset == "safe")
    {
        return OptimizationFlags{.cflags = "-O2 -pipe",
                                 .cxxflags = "-O2 -pipe",
                                 .ldflags = "-Wl,-O1,--as-needed",
                                 .rustflags = "-C opt-level=2"};
    }
    if (preset == "aggressive")
    {
        return OptimizationFlags{.cflags = "-O3 -pipe",
                                 .cxxflags = "-O3 -pipe",
                                 .ldflags = "-Wl,-O1,--as-needed",
                                 .rustflags = "-C opt-level=3"};
    }
    if (preset == "native")
    {
        return OptimizationFlags{.cflags = "-O3 -pipe -march=native",
                                 .cxxflags = "-O3 -pipe -march=native",
                                 .ldflags = "-Wl,-O1,--as-needed",
                                 .rustflags = "-C target-cpu=native -C opt-level=3"};
    }
    return std::nullopt;
}

std::string optimization_preset_label(std::string_view preset)
{
    const std::optional<OptimizationFlags> flags = builtin_optimization_flags(preset);
    if (!flags || flags->cflags.empty())
    {
        return std::string(preset);
    }
    return std::string(preset) + " (" + flags->cflags + ")";
}

/// @brief Resolves the selected optimization preset into concrete environment flags.
///
/// @param cpu The preset `target_cpu` names, or nullptr when it is empty.
/// @return Flags for none, safe, aggressive, native, or custom optimization.
/// @throws std::runtime_error If optimize_preset is not supported, @p cpu does not match
///         target_cpu, or `native` is combined with a target CPU.
OptimizationFlags DistroConfig::effective_optimization_flags(const CpuPreset *cpu) const
{
    if (cpu == nullptr ? !target_cpu.empty() : cpu->id != target_cpu)
        throw std::runtime_error("The CPU preset '" + (cpu == nullptr ? "" : cpu->id) +
                                 "' given for the optimization flags is not [distro].target_cpu '" +
                                 target_cpu + "'");
    if (optimize_preset == "custom")
    {
        return {.cflags = cflags, .cxxflags = cxxflags, .ldflags = ldflags, .rustflags = rustflags};
    }
    std::optional<OptimizationFlags> flags = builtin_optimization_flags(optimize_preset);
    if (!flags)
        throw std::runtime_error("Unsupported optimization preset '" + optimize_preset +
                                 "'; expected none, safe, aggressive, native, or custom.");
    if (cpu == nullptr || optimize_preset == "none")
        return *flags;
    if (optimize_preset == "native")
        throw std::runtime_error("The native optimization preset builds for this host's "
                                 "processor, not for [distro].target_cpu '" +
                                 target_cpu + "'; choose safe, aggressive, or custom");
    const std::string cpu_flags = cpu->compiler_flags();
    flags->cflags += " " + cpu_flags;
    flags->cxxflags += " " + cpu_flags;
    flags->rustflags = "-C target-cpu=" + cpu->rust_target_cpu() + " " + flags->rustflags;
    return *flags;
}
} // namespace alfs::core
