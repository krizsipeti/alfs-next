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
bool MlfsPolicy::include_external_dependency_links(bool /*has_package_section*/) const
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
bool MlfsPolicy::auto_schedules_page(std::string_view page_id) const
{
    return page_id == "ch-tools-cleanup" || page_id == "ch-system-cleanup";
}

/// @brief Lists the `multilib` and `ml-<version>` branches and the multilib release tags.
/// @param kind Branch or tag.
/// @param name Branch or tag name.
/// @return True for names of the multilib book.
/// @throws None.
bool MlfsPolicy::lists_revision_ref(RevisionRefKind kind, std::string_view name) const
{
    if (kind == RevisionRefKind::Tag)
    {
        return is_release_tag(name);
    }
    return name == "multilib" || is_release_name(name, "ml-");
}

/// @brief Accepts the multilib release tags `ml-13.1` and `ml-r12.3`.
/// @param name Tag name.
/// @return True for a multilib release tag.
/// @throws None.
bool MlfsPolicy::is_release_tag(std::string_view name) const
{
    return is_release_name(name, "ml-") || is_release_name(name, "ml-r");
}
} // namespace alfs::parser
