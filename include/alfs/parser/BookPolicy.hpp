#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/ExecContext.hpp"

#include <filesystem>
#include <string>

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

    /// @brief Tells whether a package page's "Configuring" sections are part of its build.
    ///
    /// @details The LFS/MLFS base system runs them (nsswitch.conf, tzdata,
    /// ld.so.conf, shadow and vim setup); BLFS-style books leave
    /// configuration to the user.
    ///
    /// @return True when `role="configuration"` sections of package pages are built.
    /// @throws None.
    [[nodiscard]] virtual bool runs_package_configuration() const { return false; }
};

} // namespace alfs::parser
