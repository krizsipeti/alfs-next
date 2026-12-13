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
    virtual core::ExecContext default_context(
        const std::filesystem::path &relative_path) const = 0;
    virtual bool is_buildable(const std::filesystem::path &relative_path) const = 0;
    virtual bool include_external_dependency_links(bool has_package_section) const = 0;
    virtual bool uses_material_artifact_pages() const = 0;
};

} // namespace alfs::parser
