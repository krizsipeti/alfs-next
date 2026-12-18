#include "alfs/parser/SlfsPolicy.hpp"

namespace alfs::parser
{
core::BookSource SlfsPolicy::book_source() const
{
    return core::BookSource::SLFS;
}
std::string SlfsPolicy::node_prefix() const
{
    return "slfs:";
}
core::ExecContext SlfsPolicy::default_context(const std::filesystem::path & /*relative_path*/) const
{
    return core::ExecContext::ChrootRoot;
}
/// @brief Tells whether an SLFS page can produce build steps.
///
/// @details The "Introduction" part only shows conventions and examples.
///
/// @param relative_path Page path relative to the book root.
/// @return False for pages under `introduction/`.
/// @throws None.
bool SlfsPolicy::is_buildable(const std::filesystem::path &relative_path) const
{
    return !relative_path.generic_string().starts_with("introduction/");
}

/// @brief Accepts SLFS's `role="config"` spelling of a configuration section.
///
/// @param role Raw section role.
/// @return `configuration` for `config`, otherwise the role itself.
/// @throws None.
std::string_view SlfsPolicy::canonical_section_role(std::string_view role) const
{
    return role == "config" ? std::string_view("configuration") : role;
}
bool SlfsPolicy::include_external_dependency_links(bool /*has_package_section*/) const
{
    return true;
}
bool SlfsPolicy::uses_material_artifact_pages() const
{
    return false;
}

/// @brief Lists SLFS configuration that is an optional choice.
///
/// @details PrismLauncher's configuration switches the default JDK and
/// samurai's replaces /usr/bin/ninja; both pages offer them only "if you
/// want".
///
/// @param section_id `id` of a configuration subsection or of the package page.
/// @return True for a listed choice.
/// @throws None.
bool SlfsPolicy::skips_configuration_example(std::string_view section_id) const
{
    return section_id == "prism-launcher" || section_id == "samurai";
}

} // namespace alfs::parser
