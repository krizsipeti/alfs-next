#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/ExecContext.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::parser
{

class BookPolicy
{
public:
    virtual ~BookPolicy() = default;

    virtual core::BookSource book_source() const = 0;
    virtual std::string node_prefix() const = 0;
    virtual core::ExecContext default_context(const std::filesystem::path &relative_path) const = 0;
    virtual bool is_buildable(const std::filesystem::path &relative_path) const = 0;
    virtual bool include_external_dependency_links(bool has_package_section) const = 0;
    virtual bool uses_material_artifact_pages() const = 0;

    /// @brief Tells whether a failing configuration command fails its package.
    ///
    /// @details Every book's `role="configuration"` package sections are built
    /// (like jhalfs). The LFS/MLFS base system needs each of them
    /// (nsswitch.conf, tzdata, ld.so.conf, shadow), so a failure is fatal
    /// there. Companion-book configuration also holds examples and checks
    /// meant for a running system, so a failure is only logged.
    ///
    /// @return True when configuration steps must succeed.
    /// @throws None.
    [[nodiscard]] virtual bool strict_configuration() const { return false; }

    /// @brief Tells whether the runner writes the file a placeholder command would.
    ///
    /// @details Such a command is left out without a warning, for example the
    /// LFS `/etc/localtime` link (`<xxx>`), which the runner creates from
    /// `[system].timezone`.
    ///
    /// @param placeholder Placeholder written as `<name>`.
    /// @return True when the runner's system configuration covers it.
    /// @throws None.
    [[nodiscard]] virtual bool
    runner_fills_placeholder([[maybe_unused]] std::string_view placeholder) const
    {
        return false;
    }

    /// @brief Tells whether a configuration subsection is only an example to adapt.
    ///
    /// @details Some pages show alternatives (two firewall scripts, monitor
    /// modelines, sample server setups) that the reader picks from; running
    /// them all would install an arbitrary choice.
    ///
    /// @param section_id `id` of a configuration subsection or of the package page.
    /// @return True when the configuration commands there stay out of the build.
    /// @throws None.
    [[nodiscard]] virtual bool
    skips_configuration_example([[maybe_unused]] std::string_view section_id) const
    {
        return false;
    }

    /// @brief Maps a book's section role to the role the loader understands.
    ///
    /// @details Lets a policy accept book-specific spellings, such as SLFS's
    /// `role="config"` for `configuration`.
    ///
    /// @param role Raw `role` attribute of a section.
    /// @return Canonical role name.
    /// @throws None.
    [[nodiscard]] virtual std::string_view canonical_section_role(std::string_view role) const
    {
        return role;
    }
};

} // namespace alfs::parser
