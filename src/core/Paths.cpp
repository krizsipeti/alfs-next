#include "alfs/core/Paths.hpp"

namespace alfs::core
{
std::filesystem::path normal_path(const std::filesystem::path &path)
{
    std::filesystem::path normal = path.lexically_normal();
    if (!normal.empty() && !normal.has_filename() && normal.has_relative_path())
        normal = normal.parent_path();
    return normal;
}

std::filesystem::path absolute_normal_path(const std::filesystem::path &path)
{
    return normal_path(std::filesystem::absolute(path));
}

bool is_same_or_below(const std::filesystem::path &path, const std::filesystem::path &prefix)
{
    if (prefix.empty())
        return false;
    const std::filesystem::path normal = normal_path(path);
    const std::filesystem::path base = normal_path(prefix);
    auto part = normal.begin();
    for (const std::filesystem::path &component : base)
    {
        if (part == normal.end() || *part != component)
            return false;
        ++part;
    }
    return true;
}
} // namespace alfs::core
