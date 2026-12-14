#include "alfs/parser/MlfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource MlfsPolicy::book_source() const
{
    return core::BookSource::MLFS;
}
std::string MlfsPolicy::node_prefix() const
{
    return "mlfs:";
}
core::ExecContext MlfsPolicy::default_context(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/")
               ? core::ExecContext::HostCrossUser
               : core::ExecContext::ChrootRoot;
}
bool MlfsPolicy::is_buildable(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/") ||
           path.starts_with("chapter07/") || path.starts_with("chapter08/") ||
           path.starts_with("chapter09/") || path.starts_with("chapter10/") ||
           path.starts_with("chapter11/");
}
bool MlfsPolicy::include_external_dependency_links(bool) const
{
    return false;
}
bool MlfsPolicy::uses_material_artifact_pages() const
{
    return true;
}

/// @brief Base-system configuration commands must succeed.
///
/// @return Always true.
/// @throws None.
bool MlfsPolicy::strict_configuration() const
{
    return true;
}

/// @brief The runner links /etc/localtime, the glibc page's `<xxx>` command.
///
/// @param placeholder Placeholder written as `<name>`.
/// @return True for `<xxx>`.
/// @throws None.
bool MlfsPolicy::runner_fills_placeholder(std::string_view placeholder) const
{
    return placeholder == "<xxx>";
}

} // namespace alfs::parser
