#pragma once

#include "alfs/parser/BookLoader.hpp"

namespace alfs::parser
{

class BlfsBookLoader final : public BookLoader
{
public:
    explicit BlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

} // namespace alfs::parser
