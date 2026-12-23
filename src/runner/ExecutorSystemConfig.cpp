#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/core/SystemConfig.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

/// @copydoc system_configuration_inputs
nlohmann::json system_configuration_inputs(const core::BuildPlan &plan)
{
    nlohmann::json settings = plan.system;
    // These configure the kernel build, not the Chapter 9-10 files.
    settings.erase("kernel_config");
    settings.erase("paper_size");
    nlohmann::json inputs = {{"settings", settings},
                             {"init_system", plan.init_system},
                             {"distro_name", plan.distro_name},
                             {"profile", plan.profile}};
    if (!plan.system.fstab_file.empty())
        inputs["fstab_sha256"] = compute_file_sha256(plan.system.fstab_file);
    return inputs;
}

/// @copydoc system_configuration_reconciliation
std::string system_configuration_reconciliation(const nlohmann::json &saved,
                                                const nlohmann::json &current)
{
    if (saved == current)
        return {};
    return "System configuration inputs changed or are unknown in this legacy checkpoint. "
           "No system configuration files were rewritten. Reconcile the target /etc files "
           "with the new plan manually, preserving local edits, then resume with "
           "--accept-system-config to record the reconciled configuration. The new inputs:\n" +
           current.dump(2);
}

/// @copydoc require_current_system_configuration
void require_current_system_configuration(const nlohmann::json &saved,
                                          const nlohmann::json &current)
{
    const std::string reconciliation = system_configuration_reconciliation(saved, current);
    if (!reconciliation.empty())
        throw std::runtime_error(reconciliation);
}

/// @details See the declaration: changed inputs are recorded only when the
/// operator passed `--accept-system-config` after reconciling the target.
void Executor::PlanRun::accept_or_require_system_configuration()
{
    nlohmann::json current = system_configuration_inputs(plan_);
    if (!opts_.accept_system_config || progress_.system_config_inputs == current)
    {
        require_current_system_configuration(progress_.system_config_inputs, current);
        return;
    }
    std::cout << (opts_.dry_run ? "[DRY-RUN CONFIG] Would record" : "[CONFIG] Recording")
              << " the changed system configuration as reconciled (--accept-system-config); "
                 "no file is rewritten\n";
    progress_.system_config_inputs = std::move(current);
    if (!opts_.dry_run)
        save_progress();
}

namespace
{
/// @brief Tells whether a path exists, counting dangling symbolic links.
/// @param path Path to inspect without following a final link.
/// @return True when any directory entry exists at the path.
/// @throws std::runtime_error If the entry cannot be inspected.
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

/// @brief Creates a file with the given contents unless an entry already exists there.
///
/// @details Resolved inside the target, as the chroot would: a symbolic link a
/// package installed on the way (even an absolute one) never leads the write
/// onto the host. The file appears complete or not at all.
///
/// @param etc Target /etc directory; its parent is the target root.
/// @param path File to create below the target; missing parent directories are created.
/// @param contents File contents.
/// @throws std::runtime_error If the file cannot be inspected or written.
void write_file_if_missing(const std::filesystem::path &etc, const std::filesystem::path &path,
                           const std::string &contents)
{
    (void)core::create_file_exclusively(path, contents, etc.parent_path());
}

/// @brief Replaces known template tokens in an existing regular configuration file.
///
/// @param rootfs Target root; @p path is resolved inside it.
/// @param path File to inspect; symlinks and missing paths are left untouched.
/// @param replacements Ordered token and replacement string pairs.
/// @return True when the file contents were changed.
/// @throws std::runtime_error If the file cannot be read or rewritten.
bool replace_file_placeholders(const std::filesystem::path &rootfs,
                               const std::filesystem::path &path,
                               const std::vector<std::pair<std::string, std::string>> &replacements)
{
    // Read and written inside the target: never through a planted link.
    std::optional<std::string> original = core::read_regular_file(path, rootfs);
    if (!original)
        return false;
    std::string contents = std::move(*original);

    // One pass over the original text: replaced text is never scanned again,
    // so a value that contains another placeholder (192.168.0.20 contains
    // 192.168.0.2) stays as configured. At each position the longest
    // placeholder wins (192.168.0.2/24 before 192.168.0.2), and an address
    // placeholder does not match inside a longer number (192.168.0.10).
    const auto is_number_part = [](char character)
    {
        return std::isdigit(static_cast<unsigned char>(character)) != 0 || character == '.';
    };
    std::string result;
    result.reserve(contents.size());
    bool changed = false;
    std::size_t position = 0;
    while (position < contents.size())
    {
        const std::pair<std::string, std::string> *best = nullptr;
        for (const auto &replacement : replacements)
        {
            const std::string &placeholder = replacement.first;
            if (placeholder.empty() || replacement.second.empty() ||
                contents.compare(position, placeholder.size(), placeholder) != 0)
                continue;
            const std::size_t end = position + placeholder.size();
            if (std::isdigit(static_cast<unsigned char>(placeholder.front())) != 0 &&
                position > 0 && is_number_part(contents[position - 1]))
                continue;
            if (std::isdigit(static_cast<unsigned char>(placeholder.back())) != 0 &&
                end < contents.size() && is_number_part(contents[end]))
                continue;
            if (best == nullptr || placeholder.size() > best->first.size())
                best = &replacement;
        }
        if (best == nullptr)
        {
            result.push_back(contents[position++]);
            continue;
        }
        result += best->second;
        position += best->first.size();
        changed = true;
    }
    if (!changed)
        return false;
    core::write_file_atomically(path, result, rootfs);
    return true;
}

/// @brief Gives an address a prefix length when it has none.
/// @param address Configured address, with or without `/<prefix>`.
/// @return The address with `/24` (IPv4) or `/64` (IPv6) when it had no prefix.
/// @throws None.
std::string address_with_prefix(const std::string &address)
{
    if (address.find('/') != std::string::npos)
        return address;
    return address + (address.find(':') != std::string::npos ? "/64" : "/24");
}

/// @brief Lists the book's example network values and their configured replacements.
///
/// @details The book's example uses 192.168.0.1 for both the gateway and the
/// DNS server; `DNS=192.168.0.1` is the longer placeholder, so the DNS line
/// gets the DNS servers and every other 192.168.0.1 the gateway.
///
/// @param system System settings with the network values.
/// @return Placeholder and replacement pairs (replace_file_placeholders picks the longest).
/// @throws None.
std::vector<std::pair<std::string, std::string>>
network_placeholder_replacements(const core::SystemConfig &system)
{
    std::vector<std::pair<std::string, std::string>> replacements;
    if (!system.network_device.empty())
        replacements.emplace_back("<network-device-name>", system.network_device);
    if (!system.ip_address.empty())
    {
        // The book's address has a prefix; a bare one is the address alone.
        replacements.emplace_back("192.168.0.2/24", address_with_prefix(system.ip_address));
        replacements.emplace_back("192.168.0.2",
                                  system.ip_address.substr(0, system.ip_address.find('/')));
    }
    if (!system.dns_server.empty())
    {
        std::string dns_lines = "DNS=" + system.dns_server;
        if (!system.secondary_dns_server.empty())
            dns_lines += "\nDNS=" + system.secondary_dns_server;
        replacements.emplace_back("DNS=192.168.0.1", dns_lines);
    }
    if (!system.gateway.empty())
        replacements.emplace_back("192.168.0.1", system.gateway);
    return replacements;
}

/// @brief Replaces placeholders in every `.network` file of the target's systemd-networkd.
/// @param rootfs Target root filesystem.
/// @param replacements Placeholder and replacement pairs.
/// @throws std::runtime_error If the directory cannot be listed or a file cannot be updated.
void replace_network_file_placeholders(
    const std::filesystem::path &rootfs,
    const std::vector<std::pair<std::string, std::string>> &replacements)
{
    const std::filesystem::path network_directory = rootfs / "etc" / "systemd" / "network";
    std::error_code directory_error;
    const std::filesystem::file_status directory_status =
        std::filesystem::symlink_status(network_directory, directory_error);
    if (directory_error == std::errc::no_such_file_or_directory)
        return;
    if (directory_error)
        throw std::runtime_error("Unable to inspect systemd network directory " +
                                 network_directory.string() + ": " + directory_error.message());
    if (!std::filesystem::is_directory(directory_status))
        return;
    std::filesystem::directory_iterator current(
        network_directory, std::filesystem::directory_options::none, directory_error);
    if (directory_error)
        throw std::runtime_error("Unable to list systemd network directory " +
                                 network_directory.string() + ": " + directory_error.message());
    const std::filesystem::directory_iterator end;
    while (current != end)
    {
        if (current->path().extension() == ".network")
            (void)replace_file_placeholders(rootfs, current->path(), replacements);
        current.increment(directory_error);
        if (directory_error)
            throw std::runtime_error("Unable to continue listing systemd network directory " +
                                     network_directory.string() + ": " + directory_error.message());
    }
}

/// @brief Replaces the book's DNS and domain placeholders in the target's /etc/resolv.conf.
/// @param rootfs Target root filesystem.
/// @param system System settings with the DNS values.
/// @throws std::runtime_error If the file cannot be updated.
void replace_resolver_placeholders(const std::filesystem::path &rootfs,
                                   const core::SystemConfig &system)
{
    std::vector<std::pair<std::string, std::string>> replacements;
    if (!system.dns_server.empty())
    {
        replacements.emplace_back("192.168.0.1", system.dns_server);
        replacements.emplace_back("<IP address of your primary nameserver>", system.dns_server);
    }
    if (!system.secondary_dns_server.empty())
        replacements.emplace_back("<IP address of your secondary nameserver>",
                                  system.secondary_dns_server);
    if (!system.domain_name.empty())
        replacements.emplace_back("<Your Domain Name>", system.domain_name);
    if (!replacements.empty())
        (void)replace_file_placeholders(rootfs, rootfs / "etc" / "resolv.conf", replacements);
}

/// @brief Applies configured systemd network values to standard book placeholders.
///
/// @details Nothing changes in DHCP mode, where the DHCP server provides the
/// values. A static mode writes its own `.network` file with real addresses,
/// so only the "none" mode rewrites `.network` files.
///
/// @param rootfs Target root filesystem containing generated network files.
/// @param plan Plan metadata and optional network values.
/// @throws std::runtime_error If a target network file cannot be inspected or updated.
void apply_systemd_network_overrides(const std::filesystem::path &rootfs,
                                     const core::BuildPlan &plan)
{
    const core::SystemConfig &system = plan.system;
    if (plan.init_system != "systemd" || system.network_mode == "dhcp")
        return;
    if (system.network_mode == "none")
    {
        const auto replacements = network_placeholder_replacements(system);
        if (!replacements.empty())
            replace_network_file_placeholders(rootfs, replacements);
    }
    replace_resolver_placeholders(rootfs, system);
}

/// @brief Tells whether /etc/hosts holds only the generated localhost entries.
/// @param path Hosts file.
/// @param hostname Host name allowed after `127.0.0.1 localhost`.
/// @return True when only the IPv4 and IPv6 localhost lines (and comments) are present.
/// @throws None.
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

/// @brief Quotes a value for os-release and lsb-release, escaping `\`, `"`, `$`, and `` ` ``.
///
/// @details os-release(5) values follow shell double-quote rules, so `$` and
/// a backquote must be escaped as well.
/// @param value Raw value.
/// @return Double-quoted value.
/// @throws std::runtime_error If the value contains a line break.
std::string os_release_quoted(std::string_view value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (const char ch : value)
    {
        if (ch == '\n' || ch == '\r')
            throw std::runtime_error("System release values must be single-line.");
        if (ch == '\\' || ch == '"' || ch == '$' || ch == '`')
            escaped.push_back('\\');
        escaped.push_back(ch);
    }
    return "\"" + escaped + "\"";
}

/// @brief Turns a distribution name into an os-release ID (lowercase letters, digits, dashes).
/// @param name Distribution name.
/// @return ID, or `custom-lfs` when nothing usable remains.
/// @throws None.
std::string release_id(std::string_view name)
{
    std::string result;
    for (const unsigned char ch : name)
    {
        if (std::isalnum(ch) != 0)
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
/// systemd-resolved drop-in. Existing files are left alone. In DHCP mode the
/// DHCP server provides the DNS servers, so nothing is written.
///
/// @param etc Target /etc directory.
/// @param plan Plan with the init system and DNS settings.
/// @throws std::runtime_error If a file cannot be written.
void write_resolver_configuration(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    const core::SystemConfig &system = plan.system;
    if (system.dns_server.empty() || system.network_mode == "dhcp")
        return;
    if (plan.init_system == "systemd")
    {
        std::string contents = "[Resolve]\nDNS=" + system.dns_server;
        if (!system.secondary_dns_server.empty())
            contents += " " + system.secondary_dns_server;
        contents += "\n";
        if (!system.domain_name.empty())
            contents += "Domains=" + system.domain_name + "\n";
        write_file_if_missing(etc, etc / "systemd" / "resolved.conf.d" / "50-alfs-dns.conf",
                              contents);
        return;
    }
    std::string contents;
    if (!system.domain_name.empty())
        contents += "domain " + system.domain_name + "\n";
    contents += "nameserver " + system.dns_server + "\n";
    if (!system.secondary_dns_server.empty())
        contents += "nameserver " + system.secondary_dns_server + "\n";
    write_file_if_missing(etc, etc / "resolv.conf", contents);
}

/// @brief Checks the network values that end up in file names and config files.
/// @param system System settings.
/// @throws std::runtime_error If the device or an address has unexpected characters.
void validate_network_values(const core::SystemConfig &system)
{
    const auto has_other_than = [](const std::string &value, std::string_view allowed)
    {
        return std::ranges::any_of(value,
                                   [allowed](char ch)
                                   {
                                       return std::isalnum(static_cast<unsigned char>(ch)) == 0 &&
                                              allowed.find(ch) == std::string_view::npos;
                                   });
    };
    if (has_other_than(system.network_device, "_.:-"))
        throw std::runtime_error(
            "Configured network device must contain only letters, digits, and _ . : -");
    for (const std::string *address :
         {&system.ip_address, &system.gateway, &system.dns_server, &system.secondary_dns_server})
    {
        if (has_other_than(*address, ".:/"))
            throw std::runtime_error("Configured network address '" + *address +
                                     "' must contain only digits, letters, and . : /");
    }
}

/// @brief Writes a systemd-networkd file for a DHCP or static network.
/// @param etc Target /etc directory.
/// @param system System settings with the network mode and values.
/// @throws std::runtime_error If the file cannot be written.
void write_networkd_configuration(const std::filesystem::path &etc,
                                  const core::SystemConfig &system)
{
    const std::filesystem::path directory = etc / "systemd" / "network";
    // Without a device name, match every wired interface.
    const std::string match =
        "[Match]\nName=" + (system.network_device.empty() ? "en* eth*" : system.network_device) +
        "\n\n";
    if (system.network_mode == "dhcp")
    {
        write_file_if_missing(etc, directory / "10-eth-dhcp.network",
                              match + "[Network]\nDHCP=ipv4\n\n[DHCPv4]\nUseDomains=true\n");
        return;
    }
    std::string contents =
        match + "[Network]\nAddress=" + address_with_prefix(system.ip_address) + "\n";
    if (!system.gateway.empty())
        contents += "Gateway=" + system.gateway + "\n";
    for (const std::string *server : {&system.dns_server, &system.secondary_dns_server})
    {
        if (!server->empty())
            contents += "DNS=" + *server + "\n";
    }
    if (!system.domain_name.empty())
        contents += "Domains=" + system.domain_name + "\n";
    write_file_if_missing(etc, directory / "10-eth-static.network", contents);
}

/// @brief Writes a SysV bootscript interface file for a DHCP or static network.
///
/// @details DHCP uses the BLFS `dhcpcd` service; a warning names the
/// missing package when the plan does not build it.
///
/// @param etc Target /etc directory.
/// @param plan Plan with the network mode and values.
/// @throws std::runtime_error If the file cannot be written.
void write_sysv_network_configuration(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    const core::SystemConfig &system = plan.system;
    const std::string device = system.network_device.empty() ? "eth0" : system.network_device;
    std::string contents = "ONBOOT=yes\nIFACE=" + device + "\n";
    if (system.network_mode == "dhcp")
    {
        contents += "SERVICE=\"dhcpcd\"\nDHCP_START=\"-b -q\"\nDHCP_STOP=\"-k\"\n";
        const bool has_dhcpcd = std::ranges::any_of(plan.nodes, [](const auto &entry)
                                                    { return entry.first.ends_with(":dhcpcd"); });
        if (!has_dhcpcd)
            std::cerr << "[WARN] SysV DHCP networking needs the BLFS dhcpcd package and its "
                         "bootscript; select blfs:dhcpcd\n";
    }
    else
    {
        const std::size_t slash = system.ip_address.find('/');
        contents += "SERVICE=ipv4-static\nIP=" + system.ip_address.substr(0, slash) + "\n";
        if (!system.gateway.empty())
            contents += "GATEWAY=" + system.gateway + "\n";
        contents +=
            "PREFIX=" +
            (slash == std::string::npos ? std::string("24") : system.ip_address.substr(slash + 1)) +
            "\n";
    }
    write_file_if_missing(etc, etc / "sysconfig" / ("ifconfig." + device), contents);
}

/// @brief Writes the network configuration for the configured network mode.
/// @param etc Target /etc directory.
/// @param plan Plan with the init system and network settings.
/// @throws std::runtime_error If the settings are unusable or a file cannot be written.
void write_network_configuration(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    const core::SystemConfig &system = plan.system;
    validate_network_values(system);
    if (system.network_mode != "dhcp" && system.network_mode != "static")
        return;
    if (system.network_mode == "static" && system.ip_address.empty())
        throw std::runtime_error("Static networking needs a configured IP address.");
    if (plan.init_system == "systemd")
        write_networkd_configuration(etc, system);
    else
        write_sysv_network_configuration(etc, plan);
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
    if (std::ranges::any_of(font,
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

    write_file_if_missing(etc, etc / "vconsole.conf",
                          "KEYMAP=" + keymap + "\n" + (font.empty() ? "" : "FONT=" + font + "\n"));
    if (plan.init_system == "systemd")
    {
        if (system.console_loglevel > 0)
            write_file_if_missing(etc, etc / "sysctl.d" / "50-alfs-console-loglevel.conf",
                                  "kernel.printk = " + loglevel + " 4 1 7\n");
        return;
    }
    std::string locale_upper = locale;
    std::ranges::transform(locale_upper, locale_upper.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    const bool unicode = locale_upper.find("UTF-8") != std::string::npos ||
                         locale_upper.find("UTF8") != std::string::npos;
    std::string contents =
        std::string("UNICODE=\"") + (unicode ? "1" : "0") + "\"\n" + "KEYMAP=\"" + keymap + "\"\n";
    if (!font.empty())
        contents += "FONT=\"" + font + "\"\n";
    if (system.console_loglevel > 0)
        contents += "LOGLEVEL=\"" + loglevel + "\"\n";
    write_file_if_missing(etc, etc / "sysconfig" / "console", contents);
}

/// @brief Installs the configured fstab file as the target's /etc/fstab.
///
/// @details The copy is resolved inside the target, as the chroot would see
/// it: neither a symbolic link at /etc/fstab nor one in an intermediate
/// directory (/etc itself included) leads it onto a host file.
///
/// @param rootfs Target root filesystem.
/// @param etc Target /etc directory below it.
/// @param fstab_file Host file to install.
/// @throws std::runtime_error If the file is missing or cannot be copied.
void install_fstab_file(const std::filesystem::path &rootfs, const std::filesystem::path &etc,
                        const std::string &fstab_file)
{
    core::copy_file_atomically(std::filesystem::absolute(fstab_file).lexically_normal(),
                               etc / "fstab", rootfs, 0644);
}

/// @brief Escapes spaces, tabs, and backslashes in an fstab field as octal sequences.
/// @param value Raw field.
/// @return Escaped field.
/// @throws None.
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
/// @brief System identity values with the defaults applied.
struct EffectiveSystem
{
    /// @brief Host name, `lfs` by default.
    std::string hostname;
    /// @brief Relative zoneinfo name, `UTC` by default.
    std::string timezone;
    /// @brief LANG value, `C.UTF-8` by default.
    std::string locale;
    /// @brief Console keymap, `us` by default.
    std::string keymap;
    /// @brief Device of /, `/dev/sda2` by default.
    std::string root_device;
    /// @brief Filesystem type of /, `ext4` by default.
    std::string root_fstype;
};

/// @brief Applies the defaults to the configured identity values.
/// @param system Configured system settings.
/// @return Values to write.
/// @throws None.
EffectiveSystem effective_system(const core::SystemConfig &system)
{
    const auto value_or = [](const std::string &value, const char *fallback)
    {
        return value.empty() ? std::string(fallback) : value;
    };
    return {.hostname = value_or(system.hostname, "lfs"),
            .timezone = value_or(system.timezone, "UTC"),
            .locale = value_or(system.locale, "C.UTF-8"),
            .keymap = value_or(system.keymap, "us"),
            .root_device = value_or(system.root_device, "/dev/sda2"),
            .root_fstype = value_or(system.root_fstype, "ext4")};
}

/// @brief Rejects values that would break the generated files or escape the rootfs.
/// @param effective Identity values with defaults.
/// @param system Configured system settings with the network values.
/// @throws std::runtime_error If the timezone is not a relative path, the hostname has
///         unexpected characters, or a value spans several lines.
void validate_system_values(const EffectiveSystem &effective, const core::SystemConfig &system)
{
    const std::filesystem::path timezone_relative(effective.timezone);
    if (timezone_relative.is_absolute() ||
        std::ranges::any_of(timezone_relative,
                            [](const std::filesystem::path &part) { return part == ".."; }))
        throw std::runtime_error("Configured timezone must be a relative zoneinfo path.");
    if (std::ranges::any_of(effective.hostname, [](unsigned char ch)
                            { return std::isalnum(ch) == 0 && ch != '-' && ch != '.'; }))
        throw std::runtime_error(
            "Configured hostname must contain only letters, digits, dots, and hyphens.");
    for (const auto &[value, name] :
         {std::pair<std::string_view, std::string_view>{effective.hostname, "hostname"},
          {effective.timezone, "timezone"},
          {effective.locale, "locale"},
          {effective.keymap, "keymap"},
          {effective.root_device, "root device"},
          {effective.root_fstype, "root filesystem type"},
          {system.network_device, "network device"},
          {system.ip_address, "IP address"},
          {system.gateway, "gateway"},
          {system.dns_server, "DNS server"},
          {system.secondary_dns_server, "secondary DNS server"},
          {system.domain_name, "domain name"}})
    {
        if (value.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos)
            throw std::runtime_error("Configured " + std::string(name) + " must be single-line.");
    }
    // These go into shell-sourced files (/etc/sysconfig/console, the
    // locale profile), so quotes, $ and backquotes must not reach them.
    const auto plain = [](std::string_view value, std::string_view extra)
    {
        return std::ranges::all_of(value,
                                   [extra](unsigned char ch)
                                   {
                                       return std::isalnum(ch) != 0 ||
                                              extra.find(static_cast<char>(ch)) !=
                                                  std::string_view::npos;
                                   });
    };
    if (!plain(effective.keymap, "._+-/"))
        throw std::runtime_error(
            "Configured keymap must contain only letters, digits, and . _ + - / characters.");
    if (!plain(effective.locale, "._@-"))
        throw std::runtime_error(
            "Configured locale must contain only letters, digits, and . _ @ - characters.");
    if (!plain(system.domain_name, ".-"))
        throw std::runtime_error(
            "Configured domain name must contain only letters, digits, dots, and hyphens.");
}

/// @brief Writes /etc/hosts, or rewrites it while it is still a generated default.
/// @param etc Target /etc directory.
/// @param hostname Host name to list for 127.0.1.1.
/// @throws std::runtime_error If the file cannot be inspected or written.
void write_hosts_file(const std::filesystem::path &etc, const std::string &hostname)
{
    const std::filesystem::path hosts = etc / "hosts";
    const std::string contents = "127.0.0.1 localhost\n"
                                 "127.0.1.1 " +
                                 hostname +
                                 "\n"
                                 "::1 localhost\n";
    if (!has_path_entry(hosts))
    {
        write_file_if_missing(etc, hosts, contents);
        return;
    }
    std::error_code status_error;
    const auto status = std::filesystem::symlink_status(hosts, status_error);
    if (status_error)
        throw std::runtime_error("Unable to inspect hosts file " + hosts.string() + ": " +
                                 status_error.message());
    if (status.type() != std::filesystem::file_type::regular ||
        !is_default_hosts_file(hosts, hostname))
        return;
    core::write_file_atomically(hosts, contents, etc.parent_path());
}

/// @brief Writes /etc/os-release and /etc/lsb-release when missing.
/// @param etc Target /etc directory.
/// @param plan Plan with the distribution name and profile.
/// @throws std::runtime_error If a file cannot be written.
void write_release_files(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    const std::string description = os_release_quoted(plan.distro_name + " (" + plan.profile + ")");
    write_file_if_missing(etc, etc / "os-release",
                          "NAME=" + os_release_quoted(plan.distro_name) + "\n" +
                              "ID=" + release_id(plan.distro_name) + "\n" +
                              "PRETTY_NAME=" + description + "\n");
    write_file_if_missing(etc, etc / "lsb-release",
                          "DISTRIB_ID=" + os_release_quoted(plan.distro_name) + "\n" +
                              "DISTRIB_RELEASE=\"rolling\"\n" +
                              "DISTRIB_CODENAME=" + os_release_quoted(plan.profile) + "\n" +
                              "DISTRIB_DESCRIPTION=" + description + "\n");
}

/// @brief Writes /etc/profile, /etc/shells, and /etc/inputrc when missing.
/// @param etc Target /etc directory.
/// @throws std::runtime_error If a file cannot be written.
void write_shell_files(const std::filesystem::path &etc)
{
    write_file_if_missing(etc, etc / "profile",
                          "if [ -d /etc/profile.d ]; then\n"
                          "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                          "    if [ -r \"$_alfs_profile\" ]; then\n"
                          "      . \"$_alfs_profile\" || true\n"
                          "    fi\n"
                          "  done\n"
                          "  unset _alfs_profile\n"
                          "fi\n");
    write_file_if_missing(etc, etc / "shells",
                          "/bin/sh\n"
                          "/bin/bash\n");
    write_file_if_missing(etc, etc / "inputrc",
                          "set bell-style none\n"
                          "set meta-flag on\n"
                          "set input-meta on\n"
                          "set convert-meta off\n"
                          "set output-meta on\n"
                          "set completion-ignore-case on\n");
}

/// @brief Installs the configured fstab file, or generates /etc/fstab when missing.
///
/// @details A SysV target also gets the book's /dev/shm and cgroup2 lines:
/// the bootscripts' mountvirtfs mounts both by their fstab entries and fails
/// the boot without them. systemd mounts them itself.
///
/// @param rootfs Target root filesystem.
/// @param etc Target /etc directory below it.
/// @param plan Plan with the init system and the optional fstab file.
/// @param effective Root device and type with defaults.
/// @throws std::runtime_error If a file cannot be copied or written.
void write_fstab(const std::filesystem::path &rootfs, const std::filesystem::path &etc,
                 const core::BuildPlan &plan, const EffectiveSystem &effective)
{
    if (!plan.system.fstab_file.empty())
        install_fstab_file(rootfs, etc, plan.system.fstab_file);
    std::string contents =
        "# file system  mount-point  type     options                 dump fsck\n" +
        fstab_field(effective.root_device) + "  /         " + fstab_field(effective.root_fstype) +
        "  defaults                1    1\n" +
        "proc            /proc        proc     nosuid,noexec,nodev     0    0\n"
        "sysfs           /sys         sysfs    nosuid,noexec,nodev     0    0\n"
        "devpts          /dev/pts     devpts   gid=5,mode=620          0    0\n"
        "tmpfs           /run         tmpfs    defaults                0    0\n"
        "devtmpfs        /dev         devtmpfs mode=0755,nosuid        0    0\n";
    if (plan.init_system != "systemd")
        contents += "tmpfs           /dev/shm     tmpfs    nosuid,nodev            0    0\n"
                    "cgroup2         /sys/fs/cgroup cgroup2 nosuid,noexec,nodev    0    0\n";
    write_file_if_missing(etc, etc / "fstab", contents);
}

/// @brief Writes the book's /etc/inittab for a SysV target when missing.
///
/// @details It comes from the book's "System V Bootscript Usage and
/// Configuration" page, which is not scheduled: its console examples (one
/// without role="nodump") would replace the configured console. Without the
/// file, sysvinit finds no default runlevel and stops the boot at its
/// "Enter runlevel:" prompt, and no bootscript runs. systemd targets get none.
///
/// @param etc Target /etc directory.
/// @param plan Plan with the init system.
/// @throws std::runtime_error If the file cannot be written.
void write_sysv_inittab(const std::filesystem::path &etc, const core::BuildPlan &plan)
{
    if (plan.init_system == "systemd")
        return;
    write_file_if_missing(etc, etc / "inittab",
                          "# Begin /etc/inittab\n"
                          "\n"
                          "id:3:initdefault:\n"
                          "\n"
                          "si::sysinit:/etc/rc.d/init.d/rc S\n"
                          "\n"
                          "l0:0:wait:/etc/rc.d/init.d/rc 0\n"
                          "l1:S1:wait:/etc/rc.d/init.d/rc 1\n"
                          "l2:2:wait:/etc/rc.d/init.d/rc 2\n"
                          "l3:3:wait:/etc/rc.d/init.d/rc 3\n"
                          "l4:4:wait:/etc/rc.d/init.d/rc 4\n"
                          "l5:5:wait:/etc/rc.d/init.d/rc 5\n"
                          "l6:6:wait:/etc/rc.d/init.d/rc 6\n"
                          "\n"
                          "ca:12345:ctrlaltdel:/sbin/shutdown -t1 -a -r now\n"
                          "\n"
                          "su:S06:once:/sbin/sulogin\n"
                          "s1:1:respawn:/sbin/sulogin\n"
                          "\n"
                          "1:2345:respawn:/sbin/agetty --noclear tty1 9600\n"
                          "2:2345:respawn:/sbin/agetty tty2 9600\n"
                          "3:2345:respawn:/sbin/agetty tty3 9600\n"
                          "4:2345:respawn:/sbin/agetty tty4 9600\n"
                          "5:2345:respawn:/sbin/agetty tty5 9600\n"
                          "6:2345:respawn:/sbin/agetty tty6 9600\n"
                          "\n"
                          "# End /etc/inittab\n");
}

/// @brief Links /etc/localtime to the zone file when both the link is missing and the zone exists.
///
/// @details Both lookups are resolved inside the target, and the link is
/// created relative to an open descriptor of the target's /etc: a symbolic
/// link planted at /etc (or higher) never lets the host be inspected or written.
///
/// @param rootfs Target root filesystem.
/// @param timezone Relative zoneinfo name, already validated.
/// @throws std::runtime_error If the link cannot be created.
void link_localtime(const std::filesystem::path &rootfs, const std::string &timezone)
{
    const std::filesystem::path zone_relative =
        std::filesystem::path("usr") / "share" / "zoneinfo" / timezone;
    const core::FileDescriptor zone_directory =
        core::open_directory_in_root(rootfs, zone_relative.parent_path(), false);
    struct stat zone_info{};
    if (!zone_directory || ::fstatat(zone_directory.get(), zone_relative.filename().c_str(),
                                     &zone_info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        return; // no such zone file inside the target
    }

    const core::FileDescriptor etc = core::open_directory_in_root(rootfs, "etc", true);
    struct stat link_info{};
    if (::fstatat(etc.get(), "localtime", &link_info, AT_SYMLINK_NOFOLLOW) == 0)
    {
        return; // anything is already there, a dangling link included
    }
    const std::string target = "/usr/share/zoneinfo/" + timezone;
    if (::symlinkat(target.c_str(), etc.get(), "localtime") != 0)
        throw std::runtime_error("Unable to create /etc/localtime: " + core::errno_text(errno));
}
} // namespace

namespace detail
{
/// @brief Creates missing Chapter 9-10 files and applies configured systemd network values.
///
/// @param rootfs Target root filesystem being prepared.
/// @param plan Plan containing system identity and network settings.
/// @throws std::runtime_error If configuration values are unsafe or files cannot be written.
void write_system_configuration(const std::filesystem::path &rootfs, const core::BuildPlan &plan)
{
    const std::filesystem::path canonical_rootfs = std::filesystem::weakly_canonical(rootfs);
    if (canonical_rootfs == canonical_rootfs.root_path())
        throw std::runtime_error(
            "Refusing to write target system configuration into the host root directory.");

    const core::SystemConfig &system = plan.system;
    const EffectiveSystem effective = effective_system(system);
    validate_system_values(effective, system);

    const std::filesystem::path etc = rootfs / "etc";
    write_file_if_missing(etc, etc / "hostname", effective.hostname + "\n");
    write_hosts_file(etc, effective.hostname);
    write_file_if_missing(etc, etc / "locale.conf", "LANG=" + effective.locale + "\n");
    write_console_configuration(etc, plan, effective.keymap, effective.locale);
    write_resolver_configuration(etc, plan);
    write_network_configuration(etc, plan);
    write_release_files(etc, plan);
    write_shell_files(etc);
    write_sysv_inittab(etc, plan);
    write_fstab(rootfs, etc, plan, effective);
    link_localtime(rootfs, effective.timezone);
    apply_systemd_network_overrides(rootfs, plan);
}
} // namespace detail

} // namespace alfs::runner
