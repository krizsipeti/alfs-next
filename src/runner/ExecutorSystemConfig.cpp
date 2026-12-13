#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/SystemConfig.hpp"
#include "alfs/runner/Executor.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
bool has_path_entry(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory)
        return false;
    if (ec)
        throw std::runtime_error("Unable to inspect system configuration path " + path.string() +
                                 ": " + ec.message());
    return status.type() != std::filesystem::file_type::not_found;
}

void write_file_if_missing(const std::filesystem::path &path, const std::string &contents)
{
    if (has_path_entry(path))
        return;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to create system configuration file " + path.string() +
                                 ".");
    output << contents;
    output.close();
    if (!output)
        throw std::runtime_error("Failed while writing system configuration file " + path.string() +
                                 ".");
}

/// @brief Replaces known template tokens in an existing regular configuration file.
///
/// @param path File to inspect; symlinks and missing paths are left untouched.
/// @param replacements Ordered token and replacement string pairs.
/// @return True when the file contents were changed.
/// @throws std::runtime_error If the file cannot be read or rewritten.
bool replace_file_placeholders(const std::filesystem::path &path,
                               const std::vector<std::pair<std::string, std::string>> &replacements)
{
    std::error_code status_error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(path, status_error);
    if (status_error == std::errc::no_such_file_or_directory)
        return false;
    if (status_error)
        throw std::runtime_error("Unable to inspect network configuration file " + path.string() +
                                 ": " + status_error.message());
    if (!std::filesystem::is_regular_file(status))
        return false;

    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read network configuration file " + path.string() +
                                 ".");
    std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error("Failed while reading network configuration file " +
                                 path.string() + ".");

    bool changed = false;
    for (const auto &[placeholder, value] : replacements)
    {
        if (placeholder.empty() || value.empty())
            continue;
        std::size_t position = 0;
        while ((position = contents.find(placeholder, position)) != std::string::npos)
        {
            contents.replace(position, placeholder.size(), value);
            position += value.size();
            changed = true;
        }
    }
    if (!changed)
        return false;

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to update network configuration file " + path.string() +
                                 ".");
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output)
        throw std::runtime_error("Failed while writing network configuration file " +
                                 path.string() + ".");
    return true;
}

/// @brief Applies configured systemd network values to standard book placeholders.
///
/// @param rootfs Target root filesystem containing generated network files.
/// @param plan Plan metadata and optional network values.
/// @return None.
/// @throws std::runtime_error If a target network file cannot be inspected or updated.
void apply_systemd_network_overrides(const std::filesystem::path &rootfs,
                                     const core::BuildPlan &plan)
{
    if (plan.init_system != "systemd")
        return;

    const core::SystemConfig &system = plan.system;
    std::vector<std::pair<std::string, std::string>> network_replacements;
    if (!system.network_device.empty())
        network_replacements.emplace_back("<network-device-name>", system.network_device);
    if (!system.ip_address.empty())
    {
        network_replacements.emplace_back("192.168.0.2/24", system.ip_address);
        network_replacements.emplace_back("192.168.0.2", system.ip_address);
    }
    if (!system.dns_server.empty())
    {
        // Before the gateway: the book's example uses one address for both.
        std::string dns_lines = "DNS=" + system.dns_server;
        if (!system.secondary_dns_server.empty())
            dns_lines += "\nDNS=" + system.secondary_dns_server;
        network_replacements.emplace_back("DNS=192.168.0.1", dns_lines);
    }
    if (!system.gateway.empty())
        network_replacements.emplace_back("192.168.0.1", system.gateway);

    if (!network_replacements.empty())
    {
        const std::filesystem::path network_directory = rootfs / "etc" / "systemd" / "network";
        std::error_code directory_error;
        const std::filesystem::file_status directory_status =
            std::filesystem::symlink_status(network_directory, directory_error);
        if (directory_error != std::errc::no_such_file_or_directory && directory_error)
        {
            throw std::runtime_error("Unable to inspect systemd network directory " +
                                     network_directory.string() + ": " + directory_error.message());
        }
        if (!directory_error && std::filesystem::is_directory(directory_status))
        {
            std::filesystem::directory_iterator current(
                network_directory, std::filesystem::directory_options::none, directory_error);
            if (directory_error)
                throw std::runtime_error("Unable to list systemd network directory " +
                                         network_directory.string() + ": " +
                                         directory_error.message());
            const std::filesystem::directory_iterator end;
            while (current != end)
            {
                if (current->path().extension() == ".network")
                {
                    (void)replace_file_placeholders(current->path(), network_replacements);
                }
                current.increment(directory_error);
                if (directory_error)
                    throw std::runtime_error(
                        "Unable to continue listing systemd network directory " +
                        network_directory.string() + ": " + directory_error.message());
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> resolver_replacements;
    if (!system.dns_server.empty())
    {
        resolver_replacements.emplace_back("192.168.0.1", system.dns_server);
        resolver_replacements.emplace_back("<IP address of your primary nameserver>",
                                           system.dns_server);
    }
    if (!system.secondary_dns_server.empty())
        resolver_replacements.emplace_back("<IP address of your secondary nameserver>",
                                           system.secondary_dns_server);
    if (!system.domain_name.empty())
        resolver_replacements.emplace_back("<Your Domain Name>", system.domain_name);
    if (!resolver_replacements.empty())
    {
        (void)replace_file_placeholders(rootfs / "etc" / "resolv.conf", resolver_replacements);
    }
}

bool is_default_hosts_file(const std::filesystem::path &path, const std::string &hostname)
{
    std::ifstream input(path);
    if (!input)
        return false;
    bool has_ipv4_localhost = false;
    bool has_ipv6_localhost = false;
    std::string line;
    while (std::getline(input, line))
    {
        std::istringstream fields(line);
        std::vector<std::string> tokens;
        std::string token;
        while (fields >> token)
            tokens.push_back(std::move(token));
        if (tokens.empty() || tokens.front().starts_with("#"))
            continue;
        if ((tokens.size() == 2 || tokens.size() == 3) && tokens[0] == "127.0.0.1" &&
            tokens[1] == "localhost" && (tokens.size() == 2 || tokens[2] == hostname))
        {
            has_ipv4_localhost = true;
        }
        else if (tokens.size() == 2 && tokens[0] == "::1" && tokens[1] == "localhost")
        {
            has_ipv6_localhost = true;
        }
        else
        {
            return false;
        }
    }
    return !input.bad() && has_ipv4_localhost && has_ipv6_localhost;
}

std::string os_release_quoted(std::string_view value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (const char ch : value)
    {
        if (ch == '\n' || ch == '\r')
            throw std::runtime_error("System release values must be single-line.");
        if (ch == '\\' || ch == '"')
            escaped.push_back('\\');
        escaped.push_back(ch);
    }
    return "\"" + escaped + "\"";
}

std::string release_id(std::string_view name)
{
    std::string result;
    for (const unsigned char ch : name)
    {
        if (std::isalnum(ch))
            result.push_back(static_cast<char>(std::tolower(ch)));
        else if (!result.empty() && result.back() != '-')
            result.push_back('-');
    }
    while (!result.empty() && result.back() == '-')
        result.pop_back();
    return result.empty() ? "custom-lfs" : result;
}

/// @brief Writes the DNS servers for the target's resolver when one is configured.
///
/// @details SysV systems get a static /etc/resolv.conf, systemd systems a
/// systemd-resolved drop-in. Existing files are left alone.
///
/// @param etc Target /etc directory.
/// @param plan Plan with the init system and DNS settings.
/// @throws std::runtime_error If a file cannot be written.
void write_resolver_configuration(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    const core::SystemConfig &system = plan.system;
    if (system.dns_server.empty())
        return;
    if (plan.init_system == "systemd")
    {
        std::string contents = "[Resolve]\nDNS=" + system.dns_server;
        if (!system.secondary_dns_server.empty())
            contents += " " + system.secondary_dns_server;
        contents += "\n";
        if (!system.domain_name.empty())
            contents += "Domains=" + system.domain_name + "\n";
        write_file_if_missing(etc / "systemd" / "resolved.conf.d" / "50-alfs-dns.conf", contents);
        return;
    }
    std::string contents;
    if (!system.domain_name.empty())
        contents += "domain " + system.domain_name + "\n";
    contents += "nameserver " + system.dns_server + "\n";
    if (!system.secondary_dns_server.empty())
        contents += "nameserver " + system.secondary_dns_server + "\n";
    write_file_if_missing(etc / "resolv.conf", contents);
}

/// @brief Writes the console keymap, font, and kernel console log level.
///
/// @details systemd reads /etc/vconsole.conf, and the log level goes to a
/// sysctl drop-in; the SysV bootscripts read /etc/sysconfig/console.
/// Existing files are left alone.
///
/// @param etc Target /etc directory.
/// @param plan Plan with the init system and console settings.
/// @param keymap Effective keymap.
/// @param locale Effective locale; a UTF-8 locale turns on SysV Unicode mode.
/// @throws std::runtime_error If the font is unsafe or a file cannot be written.
void write_console_configuration(const std::filesystem::path &etc, const core::BuildPlan &plan,
                                 const std::string &keymap, const std::string &locale)
{
    const core::SystemConfig &system = plan.system;
    const std::string &font = system.console_font;
    if (std::any_of(font.begin(), font.end(),
                    [](unsigned char ch)
                    {
                        return !std::isalnum(ch) && ch != '.' && ch != '_' && ch != '-' &&
                               ch != '+' && ch != '/';
                    }))
        throw std::runtime_error("Configured console font must contain only letters, digits, "
                                 "and . _ - + / characters.");
    if (system.console_loglevel < 0 || system.console_loglevel > 8)
        throw std::runtime_error("Configured console log level must be 1 to 8, or 0.");
    const std::string loglevel = std::to_string(system.console_loglevel);

    write_file_if_missing(etc / "vconsole.conf",
                          "KEYMAP=" + keymap + "\n" + (font.empty() ? "" : "FONT=" + font + "\n"));
    if (plan.init_system == "systemd")
    {
        if (system.console_loglevel > 0)
            write_file_if_missing(etc / "sysctl.d" / "50-alfs-console-loglevel.conf",
                                  "kernel.printk = " + loglevel + " 4 1 7\n");
        return;
    }
    std::string locale_upper = locale;
    std::transform(locale_upper.begin(), locale_upper.end(), locale_upper.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    const bool unicode = locale_upper.find("UTF-8") != std::string::npos ||
                         locale_upper.find("UTF8") != std::string::npos;
    std::string contents =
        std::string("UNICODE=\"") + (unicode ? "1" : "0") + "\"\n" + "KEYMAP=\"" + keymap + "\"\n";
    if (!font.empty())
        contents += "FONT=\"" + font + "\"\n";
    if (system.console_loglevel > 0)
        contents += "LOGLEVEL=\"" + loglevel + "\"\n";
    write_file_if_missing(etc / "sysconfig" / "console", contents);
}

/// @brief Installs the configured fstab file as the target's /etc/fstab.
/// @param etc Target /etc directory.
/// @param fstab_file Host file to install.
/// @throws std::runtime_error If the file is missing or cannot be copied.
void install_fstab_file(const std::filesystem::path &etc, const std::string &fstab_file)
{
    const std::filesystem::path source = std::filesystem::absolute(fstab_file).lexically_normal();
    std::error_code error;
    if (!std::filesystem::is_regular_file(source, error))
        throw std::runtime_error("Configured fstab file " + source.string() +
                                 " is not a regular file.");
    std::filesystem::create_directories(etc, error);
    if (!error)
        std::filesystem::copy_file(source, etc / "fstab",
                                   std::filesystem::copy_options::overwrite_existing, error);
    if (error)
        throw std::runtime_error("Unable to install fstab file " + source.string() + ": " +
                                 error.message());
}

std::string fstab_field(std::string_view value)
{
    std::string escaped;
    for (const char ch : value)
    {
        if (ch == ' ')
            escaped += "\\040";
        else if (ch == '\t')
            escaped += "\\011";
        else if (ch == '\\')
            escaped += "\\134";
        else
            escaped.push_back(ch);
    }
    return escaped;
}
} // namespace

namespace detail
{
/// @brief Creates missing Chapter 9-10 files and applies configured systemd network values.
///
/// @param rootfs Target root filesystem being prepared.
/// @param plan Plan containing system identity and network settings.
/// @return None.
/// @throws std::runtime_error If configuration values are unsafe or files cannot be written.
void write_system_configuration(const std::filesystem::path &rootfs, const core::BuildPlan &plan)
{
    const std::filesystem::path canonical_rootfs = std::filesystem::weakly_canonical(rootfs);
    if (canonical_rootfs == canonical_rootfs.root_path())
        throw std::runtime_error(
            "Refusing to write target system configuration into the host root directory.");

    const core::SystemConfig &system = plan.system;
    const std::string hostname = system.hostname.empty() ? "lfs" : system.hostname;
    const std::string timezone = system.timezone.empty() ? "UTC" : system.timezone;
    const std::string locale = system.locale.empty() ? "C.UTF-8" : system.locale;
    const std::string keymap = system.keymap.empty() ? "us" : system.keymap;
    const std::string root_device = system.root_device.empty() ? "/dev/sda2" : system.root_device;
    const std::string root_fstype = system.root_fstype.empty() ? "ext4" : system.root_fstype;
    const std::filesystem::path timezone_relative(timezone);
    if (timezone_relative.is_absolute() ||
        std::any_of(timezone_relative.begin(), timezone_relative.end(),
                    [](const std::filesystem::path &part) { return part == ".."; }))
        throw std::runtime_error("Configured timezone must be a relative zoneinfo path.");
    const std::filesystem::path zoneinfo =
        rootfs / "usr" / "share" / "zoneinfo" / timezone_relative;
    if (std::any_of(hostname.begin(), hostname.end(),
                    [](unsigned char ch) { return !std::isalnum(ch) && ch != '-' && ch != '.'; }))
        throw std::runtime_error(
            "Configured hostname must contain only letters, digits, dots, and hyphens.");
    for (const auto &[value, name] :
         {std::pair<std::string_view, std::string_view>{hostname, "hostname"},
          {timezone, "timezone"},
          {locale, "locale"},
          {keymap, "keymap"},
          {root_device, "root device"},
          {root_fstype, "root filesystem type"},
          {system.network_device, "network device"},
          {system.ip_address, "IP address"},
          {system.gateway, "gateway"},
          {system.dns_server, "DNS server"},
          {system.secondary_dns_server, "secondary DNS server"},
          {system.domain_name, "domain name"}})
    {
        if (value.find_first_of("\r\n") != std::string_view::npos)
            throw std::runtime_error("Configured " + std::string(name) + " must be single-line.");
    }

    const std::filesystem::path etc = rootfs / "etc";
    write_file_if_missing(etc / "hostname", hostname + "\n");
    write_file_if_missing(etc / "profile", "if [ -d /etc/profile.d ]; then\n"
                                           "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                                           "    if [ -r \"$_alfs_profile\" ]; then\n"
                                           "      . \"$_alfs_profile\" || true\n"
                                           "    fi\n"
                                           "  done\n"
                                           "  unset _alfs_profile\n"
                                           "fi\n");

    const std::filesystem::path hosts = etc / "hosts";
    const std::string hosts_contents = "127.0.0.1 localhost\n"
                                       "127.0.1.1 " +
                                       hostname +
                                       "\n"
                                       "::1 localhost\n";
    if (!has_path_entry(hosts))
        write_file_if_missing(hosts, hosts_contents);
    else
    {
        std::error_code status_error;
        const auto status = std::filesystem::symlink_status(hosts, status_error);
        if (status_error)
            throw std::runtime_error("Unable to inspect hosts file " + hosts.string() + ": " +
                                     status_error.message());
        if (status.type() == std::filesystem::file_type::regular &&
            is_default_hosts_file(hosts, hostname))
        {
            std::ofstream output(hosts, std::ios::binary | std::ios::trunc);
            if (!output)
                throw std::runtime_error("Unable to update default " + hosts.string() + ".");
            output << hosts_contents;
            output.close();
            if (!output)
                throw std::runtime_error("Failed while writing " + hosts.string() + ".");
        }
    }

    write_file_if_missing(etc / "locale.conf", "LANG=" + locale + "\n");
    write_console_configuration(etc, plan, keymap, locale);
    write_resolver_configuration(etc, plan);
    write_file_if_missing(etc / "os-release",
                          "NAME=" + os_release_quoted(plan.distro_name) + "\n" +
                              "ID=" + release_id(plan.distro_name) + "\n" + "PRETTY_NAME=" +
                              os_release_quoted(plan.distro_name + " (" + plan.profile + ")") +
                              "\n");
    write_file_if_missing(
        etc / "lsb-release",
        "DISTRIB_ID=" + os_release_quoted(plan.distro_name) + "\n" +
            "DISTRIB_RELEASE=\"rolling\"\n" +
            "DISTRIB_CODENAME=" + os_release_quoted(plan.profile) + "\n" + "DISTRIB_DESCRIPTION=" +
            os_release_quoted(plan.distro_name + " (" + plan.profile + ")") + "\n");
    write_file_if_missing(etc / "shells", "/bin/sh\n"
                                          "/bin/bash\n");
    write_file_if_missing(etc / "inputrc", "set bell-style none\n"
                                           "set meta-flag on\n"
                                           "set input-meta on\n"
                                           "set convert-meta off\n"
                                           "set output-meta on\n"
                                           "set completion-ignore-case on\n");
    if (!system.fstab_file.empty())
        install_fstab_file(etc, system.fstab_file);
    write_file_if_missing(
        etc / "fstab",
        "# file system  mount-point  type     options                 dump fsck\n" +
            fstab_field(root_device) + "  /         " + fstab_field(root_fstype) +
            "  defaults                1    1\n" +
            "proc            /proc        proc     nosuid,noexec,nodev     0    0\n"
            "sysfs           /sys         sysfs    nosuid,noexec,nodev     0    0\n"
            "devpts          /dev/pts     devpts   gid=5,mode=620          0    0\n"
            "tmpfs           /run         tmpfs    defaults                0    0\n"
            "devtmpfs        /dev         devtmpfs mode=0755,nosuid        0    0\n");

    const std::filesystem::path localtime = etc / "localtime";
    if (!has_path_entry(localtime) && std::filesystem::exists(zoneinfo))
    {
        std::filesystem::create_directories(etc);
        std::filesystem::create_symlink(
            std::filesystem::path("/usr/share/zoneinfo") / timezone_relative, localtime);
    }
    apply_systemd_network_overrides(rootfs, plan);
}
} // namespace detail

} // namespace alfs::runner
