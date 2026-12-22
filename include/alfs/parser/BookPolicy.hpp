#pragma once

#include "alfs/core/BookSource.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/parser/BookRefs.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace alfs::parser
{

class BookPolicy
{
public:
    BookPolicy() = default;
    BookPolicy(const BookPolicy &) = delete;
    BookPolicy &operator=(const BookPolicy &) = delete;
    BookPolicy(BookPolicy &&) = delete;
    BookPolicy &operator=(BookPolicy &&) = delete;
    virtual ~BookPolicy() = default;

    virtual core::BookSource book_source() const = 0;
    virtual std::string node_prefix() const = 0;
    virtual core::ExecContext default_context(const std::filesystem::path &relative_path) const = 0;
    virtual bool is_buildable(const std::filesystem::path &relative_path) const = 0;
    virtual bool include_external_dependency_links(bool has_package_section) const = 0;
    virtual bool uses_material_artifact_pages() const = 0;

    /// @brief Tells whether the base system runs a page that has no package section.
    ///
    /// @details A base-book page is built with the base system when it has a
    /// package section (core::PackageNode::auto_schedule); any other page with
    /// commands runs only when it is selected or referenced. A policy names the
    /// pages without a package that the book still has every reader run, such
    /// as the LFS "Cleaning up" pages. Their commands must work on a finished
    /// system too: a rebuilt earlier base package (`--resume` cascade) runs
    /// them again.
    ///
    /// @param page_id `id` of the page's top-level section.
    /// @return True when the page is built with the base system.
    /// @throws None.
    [[nodiscard]] virtual bool auto_schedules_page([[maybe_unused]] std::string_view page_id) const
    {
        return false;
    }

    /// @brief Tells whether a failing configuration command fails its package.
    ///
    /// @details Every book's `role="configuration"` package sections are built
    /// (like jhalfs). The LFS/MLFS base system needs each of them
    /// (nsswitch.conf, tzdata, ld.so.conf, shadow), so a failure is fatal
    /// there. Companion-book configuration also holds examples and checks
    /// meant for a running system, so a failure is only logged.
    ///
    /// @return True when configuration steps must succeed.
    /// @throws None.
    [[nodiscard]] virtual bool strict_configuration() const { return false; }

    /// @brief Tells whether the runner writes the file a placeholder command would.
    ///
    /// @details Such a command is left out without a warning, for example the
    /// LFS `/etc/localtime` link (`<xxx>`), which the runner creates from
    /// `[system].timezone`.
    ///
    /// @param placeholder Placeholder written as `<name>`.
    /// @return True when the runner's system configuration covers it.
    /// @throws None.
    [[nodiscard]] virtual bool
    runner_fills_placeholder([[maybe_unused]] std::string_view placeholder) const
    {
        return false;
    }

    /// @brief Tells whether a configuration subsection is only an example to adapt.
    ///
    /// @details Some pages show alternatives (two firewall scripts, monitor
    /// modelines, sample server setups) that the reader picks from; running
    /// them all would install an arbitrary choice.
    ///
    /// @param section_id `id` of a configuration subsection or of the package page.
    /// @return True when the configuration commands there stay out of the build.
    /// @throws None.
    [[nodiscard]] virtual bool
    skips_configuration_example([[maybe_unused]] std::string_view section_id) const
    {
        return false;
    }

    /// @brief Maps a book's section role to the role the loader understands.
    ///
    /// @details Lets a policy accept book-specific spellings, such as SLFS's
    /// `role="config"` for `configuration`.
    ///
    /// @param role Raw `role` attribute of a section.
    /// @return Canonical role name.
    /// @throws None.
    [[nodiscard]] virtual std::string_view canonical_section_role(std::string_view role) const
    {
        return role;
    }

    /// @brief Tells whether the revision picker lists a branch or tag before "Show all".
    ///
    /// @details The default keeps `trunk`, `stable`, release branches such as
    /// `12.4`, and release tags (is_release_tag()); work and personal
    /// branches, release candidates, and generated tags stay hidden.
    ///
    /// @param kind RevisionRefKind::Branch or RevisionRefKind::Tag.
    /// @param name Branch name without `origin/`, or tag name.
    /// @return True when the name is listed by default.
    /// @throws None.
    [[nodiscard]] virtual bool lists_revision_ref(RevisionRefKind kind, std::string_view name) const
    {
        if (kind == RevisionRefKind::Tag)
        {
            return is_release_tag(name);
        }
        return name == "trunk" || name == "stable" || is_release_name(name, "");
    }

    /// @brief Tells whether a tag marks a stable release of the book.
    ///
    /// @details The default accepts `r12.4` and `12.4`.
    ///
    /// @param name Tag name.
    /// @return True for a release tag; the newest one is offered as "Latest release tag".
    /// @throws None.
    [[nodiscard]] virtual bool is_release_tag(std::string_view name) const
    {
        return is_release_name(name, "r") || is_release_name(name, "");
    }
};

} // namespace alfs::parser
