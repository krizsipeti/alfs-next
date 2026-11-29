#pragma once

#include "alfs/parser/BookLoader.hpp"

namespace alfs::parser
{

class GlfsBookLoader final : public BookLoader
{
public:
    explicit GlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
    bool include_external_dependency_links(bool has_package_section) const override;
};

} // namespace alfs::parser
