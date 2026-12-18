#include "alfs/parser/BlfsPolicy.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace alfs::parser
{
core::BookSource BlfsPolicy::book_source() const
{
    return core::BookSource::BLFS;
}
std::string BlfsPolicy::node_prefix() const
{
    return "blfs:";
}
core::ExecContext BlfsPolicy::default_context(const std::filesystem::path & /*relative_path*/) const
{
    return core::ExecContext::ChrootRoot;
}
/// @brief Tells whether a BLFS page can produce build steps.
///
/// @details Part I ("Introduction": conventions, building notes) only shows
/// example commands; jhalfs leaves it out as well.
///
/// @param relative_path Page path relative to the book root.
/// @return False for pages under `introduction/`.
/// @throws None.
bool BlfsPolicy::is_buildable(const std::filesystem::path &relative_path) const
{
    return !relative_path.generic_string().starts_with("introduction/");
}
bool BlfsPolicy::include_external_dependency_links(bool /*has_package_section*/) const
{
    return false;
}
bool BlfsPolicy::uses_material_artifact_pages() const
{
    return false;
}

/// @brief Lists BLFS configuration that is an example to adapt.
///
/// @details The iptables firewall scripts are alternatives for different
/// networks; the Xorg input and display tuning uses sample devices and
/// modelines; the Kea, Git, and Subversion server setups and the dhcpcd and
/// bridge interface files use sample addresses, repositories, and
/// interfaces (the runner writes the network configuration itself). The
/// Xorg library links apply only to a prefix other than /usr, and TigerVNC
/// maps display :1 to whoever runs the command (root here).
///
/// @param section_id `id` of a configuration subsection or of the package page.
/// @return True for a listed example.
/// @throws None.
bool BlfsPolicy::skips_configuration_example(std::string_view section_id) const
{
    static constexpr std::array<std::string_view, 19> kExamples = {
        "fw-persFw-ipt",    "fw-masqRouter-ipt", "fw-busybox-ipt",
        "xinput",           "xdisplay",          "kea-dhcp-config",
        "keactrl-config",   "kea-sysd-config",   "kea-ctrl-agent-config",
        "kea-dhcp4-config", "kea-dhcp6-config",  "kea-dhcp-ddns-config",
        "gitserver-init",   "svnserver-init",    "dhcpcd-init",
        "dhcpcd-init2",     "dhcpcd-init3",      "xorg7-lib",
        "tigervnc"};
    return std::ranges::find(kExamples, section_id) != kExamples.end() ||
           section_id.starts_with("bridgeutils-init");
}

} // namespace alfs::parser
