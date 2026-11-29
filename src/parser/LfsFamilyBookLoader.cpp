#include "alfs/parser/LfsFamilyBookLoader.hpp"
#include <string>

namespace alfs::parser
{

LfsFamilyBookLoader::LfsFamilyBookLoader(std::string init_system)
    : BookLoader(std::move(init_system)) {}

core::ExecContext LfsFamilyBookLoader::default_context(
    const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    if (path.starts_with("chapter05/") || path.starts_with("chapter06/"))
        return core::ExecContext::HostCrossUser;
    return core::ExecContext::ChrootRoot;
}

bool LfsFamilyBookLoader::is_buildable(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/") ||
           path.starts_with("chapter07/") || path.starts_with("chapter08/") ||
           path.starts_with("chapter09/") || path.starts_with("chapter10/") ||
           path.starts_with("chapter11/");
}

} // namespace alfs::parser
