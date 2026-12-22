#include "alfs/parser/LfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource LfsPolicy::book_source() const
{
    return core::BookSource::LFS;
}
std::string LfsPolicy::node_prefix() const
{
    return "lfs:";
}
core::ExecContext LfsPolicy::default_context(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/")
               ? core::ExecContext::HostCrossUser
               : core::ExecContext::ChrootRoot;
}
bool LfsPolicy::is_buildable(const std::filesystem::path &relative) const
{
    const std::string path = relative.generic_string();
    return path.starts_with("chapter05/") || path.starts_with("chapter06/") ||
           path.starts_with("chapter07/") || path.starts_with("chapter08/") ||
           path.starts_with("chapter09/") || path.starts_with("chapter10/") ||
           path.starts_with("chapter11/");
}
bool LfsPolicy::include_external_dependency_links(bool /*has_package_section*/) const
{
    return false;
}
bool LfsPolicy::uses_material_artifact_pages() const
{
    return true;
}

/// @brief Base-system configuration commands must succeed.
///
/// @return Always true.
/// @throws None.
bool LfsPolicy::strict_configuration() const
{
    return true;
}

/// @brief The runner links /etc/localtime, the glibc page's `<xxx>` command.
///
/// @param placeholder Placeholder written as `<name>`.
/// @return True for `<xxx>`.
/// @throws None.
bool LfsPolicy::runner_fills_placeholder(std::string_view placeholder) const
{
    return placeholder == "<xxx>";
}

/// @brief Builds the book's "Cleaning up" pages with the base system.
///
/// @details Chapter 7's page removes the temporary system's documentation,
/// its libtool archives, and `/tools` (its backup and restore commands run
/// outside the chroot and are `role="nodump"`, so they stay out). Chapter 8's
/// page empties `/tmp`, removes the libtool archives and the cross-toolchain
/// leftovers, and deletes the `tester` account. The Stripping page stays out:
/// `build --strip` replaces it.
///
/// @param page_id `id` of the page's top-level section.
/// @return True for `ch-tools-cleanup` and `ch-system-cleanup`.
/// @throws None.
bool LfsPolicy::auto_schedules_page(std::string_view page_id) const
{
    return page_id == "ch-tools-cleanup" || page_id == "ch-system-cleanup";
}

} // namespace alfs::parser
