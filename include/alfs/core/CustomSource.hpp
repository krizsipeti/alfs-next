#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Where `custom-update` looks for the releases of a custom package.
enum class CustomSourceType : std::uint8_t
{
    /// @brief Tags (or one branch) of any Git repository, read with `git ls-remote`.
    Git,
    /// @brief Releases of a GitHub repository, read from the GitHub REST API.
    GitHub,
    /// @brief Links on a web page that lists the release files (a download directory).
    Html,
    /// @brief Files of a SourceForge project, read from the project's RSS feed.
    SourceForge
};

/// @brief The `[package.source]` table of a custom package recipe: how its releases are found.
struct CustomSource
{
    /// @brief Kind of upstream.
    CustomSourceType type = CustomSourceType::Git;
    /// @brief `git`: repository URL (`https://`, `http://`, `git://`, or the absolute path of
    ///        a local repository); `html`: URL of the page listing the files.
    std::string url;
    /// @brief `github`: `owner/name` of the repository.
    std::string repo;
    /// @brief `sourceforge`: project name, as in `sourceforge.net/projects/<project>`.
    std::string project;
    /// @brief `sourceforge`: folder of the release files inside the project's files; empty
    ///        for all of them.
    std::string path;
    /// @brief `git`: follow the newest commit of this branch instead of release tags.
    std::string branch;
    /// @brief `git`, `github`: pattern a tag must match as a whole, its first capture group
    ///        being the version; empty for the default tag rules (version_from_tag()).
    std::string tag_pattern;
    /// @brief `html`, `sourceforge`, `github`: pattern a file name must match as a whole,
    ///        its first capture group being the version; empty for the default file rules
    ///        (version_from_filename(); on GitHub, release assets named after their version).
    std::string file_pattern;
    /// @brief `git`: URL template of the source archive of a tag or commit, with `{tag}`,
    ///        `{version}`, `{commit}`, and `{name}` (the repository name); empty for the
    ///        archives of GitHub, GitLab, and Codeberg (default_archive_template()).
    std::string archive;
    /// @brief Stay on a release series, such as `2` or `2.30`; empty for every series.
    std::string series;
    /// @brief Accept pre-releases (`rc`, `beta`, ..., or a GitHub pre-release).
    bool prerelease = false;
};

/// @brief Returns the name of a source type as written in a recipe.
/// @param type Source type.
/// @return `git`, `github`, `html`, or `sourceforge`.
/// @throws None.
[[nodiscard]] std::string_view custom_source_type_name(CustomSourceType type);

/// @brief Returns the archive URL template of a well-known Git host.
///
/// @details `https://github.com/<owner>/<name>` gives GitHub's tag and commit archives,
/// `https://gitlab.com/<group>/.../<name>` GitLab's, and `https://codeberg.org/<owner>/<name>`
/// Codeberg's; a trailing `.git` or `/` is ignored.
///
/// @param git_url Repository URL.
/// @param commit True for the archive of a commit (`{commit}`), false for a tag's (`{tag}`).
/// @return Template for expand_archive_template(), or empty for another host.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string default_archive_template(std::string_view git_url, bool commit);

/// @brief Returns the repository name of a Git URL or a GitHub `owner/name`.
/// @param url_or_repo Repository URL or `owner/name`.
/// @return Last path component without `.git`, such as `qBittorrent`; empty when there is none.
/// @throws None.
[[nodiscard]] std::string repository_name(std::string_view url_or_repo);

/// @brief Checks a source table that was read from a recipe.
/// @param source Source settings.
/// @param pinned_version The recipe's `version` (a pinned release), or empty.
/// @return One message per problem; empty when the source can be used.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<std::string> custom_source_problems(const CustomSource &source,
                                                              std::string_view pinned_version);

/// @brief Describes a source and a pinned version in one canonical text.
///
/// @details The lock stores this text with each release, so a release resolved for
/// other source settings is recognized as stale. The text is a JSON object with sorted
/// keys holding only the settings that differ from their defaults.
///
/// @param source Source settings.
/// @param pinned_version The recipe's pinned version, or empty.
/// @return The canonical description.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string custom_source_key(const CustomSource &source,
                                            std::string_view pinned_version);

/// @brief Fills a URL template.
/// @param url_template Template with `{tag}`, `{version}`, `{commit}`, and `{name}`.
/// @param tag Tag of the release.
/// @param version Version of the release.
/// @param commit Commit of the release.
/// @param name Repository or package name.
/// @return The URL.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string expand_archive_template(std::string_view url_template,
                                                  std::string_view tag, std::string_view version,
                                                  std::string_view commit, std::string_view name);

} // namespace alfs::core
