#pragma once

#include "alfs/parser/BookLoader.hpp"

namespace alfs::parser
{

class LfsFamilyBookLoader : public BookLoader
{
public:
    explicit LfsFamilyBookLoader(std::string init_system = "systemd");

protected:
    core::ExecContext default_context(
        const std::filesystem::path &relative_path) const override;
    bool is_buildable(const std::filesystem::path &relative_path) const override;
};

} // namespace alfs::parser
