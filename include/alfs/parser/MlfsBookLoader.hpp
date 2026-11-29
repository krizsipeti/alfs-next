#pragma once

#include "alfs/parser/LfsFamilyBookLoader.hpp"

namespace alfs::parser
{

class MlfsBookLoader final : public LfsFamilyBookLoader
{
public:
    explicit MlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

} // namespace alfs::parser
