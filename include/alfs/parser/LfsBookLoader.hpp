#pragma once

#include "alfs/parser/LfsFamilyBookLoader.hpp"

namespace alfs::parser
{

class LfsBookLoader final : public LfsFamilyBookLoader
{
public:
    explicit LfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

} // namespace alfs::parser
