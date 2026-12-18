#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace alfs::core
{

/// @brief Stores target system configuration used by generated system files.
struct SystemConfig
{
    std::string hostname = "lfs";
    std::string timezone = "UTC";
    std::string locale = "C.UTF-8";
    std::string keymap = "us";
    std::string paper_size = "A4";
    std::string kernel_config;
    std::string root_device = "/dev/sda2";
    std::string root_fstype = "ext4";
    /// @brief Network configuration to write: "none", "dhcp", or "static".
    std::string network_mode = "none";
    /// @brief Optional network interface name.
    std::string network_device;
    /// @brief Optional static IP address and prefix.
    std::string ip_address;
    /// @brief Optional static network gateway.
    std::string gateway;
    /// @brief Optional DNS server.
    std::string dns_server;
    /// @brief Optional secondary DNS server.
    std::string secondary_dns_server;
    /// @brief Optional DNS domain name.
    std::string domain_name;
    /// @brief Optional console font.
    std::string console_font;
    /// @brief Kernel console log level 1-8, or 0 for the kernel default.
    int console_loglevel = 0;
    /// @brief Optional host file installed as /etc/fstab.
    std::string fstab_file;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(SystemConfig, hostname, timezone, locale, keymap,
                                                paper_size, kernel_config, root_device, root_fstype,
                                                network_mode, network_device, ip_address, gateway,
                                                dns_server, secondary_dns_server, domain_name,
                                                console_font, console_loglevel, fstab_file)
};

} // namespace alfs::core
