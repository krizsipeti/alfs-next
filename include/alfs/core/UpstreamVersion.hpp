#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

/// @brief Tells whether a text is usable as the version of a tracked custom package.
///
/// @details The version names the package's source file (`<id>-<version>.tar.gz`) and
/// appears in messages, so it starts with a letter or digit and holds only letters,
/// digits, `.`, `_`, `+`, `~`, and `-` (at most 64 characters).
///
/// @param version Candidate version.
/// @return True for an acceptable version.
/// @throws None.
[[nodiscard]] bool is_valid_upstream_version(std::string_view version);

/// @brief Compares two upstream version strings.
///
/// @details Both are split into runs of digits and runs of letters; every other
/// character only separates them. Digit runs compare as numbers (of any length),
/// letter runs without regard to case, and a digit run is newer than a letter run
/// at the same place. When one version is a prefix of the other, the longer one is
/// newer unless its next run is a pre-release word (`alpha`, `beta`, `rc`, `pre`,
/// `preview`, `dev`, `snapshot`, `nightly`, or `a`/`b` followed by digits), so
/// `1.0rc1` is older than `1.0` and `1.0.1` newer.
///
/// @param left First version.
/// @param right Second version.
/// @return A negative number when @p left is older, 0 when both are equal, a positive
///         number when @p left is newer.
/// @throws None.
[[nodiscard]] int compare_versions(std::string_view left, std::string_view right);

/// @brief Tells whether a version names a pre-release.
///
/// @details A version is a pre-release when one of its letter runs (see
/// compare_versions()) is a pre-release word. A letter suffix of a stable release,
/// such as `1.0.2a` or `0.15.1b`, is not one.
///
/// @param version Version to inspect.
/// @return True for `2.0rc1`, `1.4.0-beta2`, `3.0a1`; false for `1.2.3` and `1.0.2a`.
/// @throws None.
[[nodiscard]] bool is_prerelease_version(std::string_view version);

/// @brief Tells whether a version belongs to a release series.
///
/// @param version Version such as `2.30.1`.
/// @param series Leading version numbers such as `2` or `2.30`; empty accepts every version.
/// @return True when the version's leading numbers equal the series' numbers.
/// @throws None.
[[nodiscard]] bool version_in_series(std::string_view version, std::string_view series);

/// @brief Reads the version out of a Git tag with the default tag rules.
///
/// @details A leading package name from @p names followed by `-` or `_`, then
/// `release-`, `version-`, `rel-`, `ver-` (any case, also with `_`), or `v`/`V` is
/// skipped. The rest must start with a digit; a rest written with `_` instead of
/// dots (`8_5_0`) gets dots. Tags such as `v1.2.3`, `release-5.1.2`, `curl-8_5_0`,
/// and `libebml-1.4.5` give `1.2.3`, `5.1.2`, `8.5.0`, and `1.4.5`.
///
/// @param tag Tag name without `refs/tags/`.
/// @param names Package names a tag may start with (the ID, the name, the repository name).
/// @return The version, or no value when the tag does not look like a release.
/// @throws None.
[[nodiscard]] std::optional<std::string> version_from_tag(std::string_view tag,
                                                          const std::vector<std::string> &names);

/// @brief Reads the version out of a source file name with the default file rules.
///
/// @details The name must be `<name>-<version>` or `<name>_<version>` (the name from
/// @p names, compared without regard to case, the version optionally after a `v`)
/// followed by a source archive suffix (see source_archive_suffix()).
///
/// @param filename File name such as `dnsmasq-2.91.tar.xz`.
/// @param names Package names the file may start with.
/// @return The version, or no value when the name does not fit.
/// @throws None.
[[nodiscard]] std::optional<std::string>
version_from_filename(std::string_view filename, const std::vector<std::string> &names);

/// @brief Returns the source archive suffix a file name ends with.
///
/// @details Known suffixes are `.tar.xz`, `.tar.zst`, `.tar.bz2`, `.tar.lz`,
/// `.tar.lzma`, `.tar.gz`, `.txz`, `.tbz2`, `.tgz`, `.zip`, and `.tar`, compared
/// without regard to case.
///
/// @param filename File name.
/// @return The suffix as written in @p filename, or an empty view.
/// @throws None.
[[nodiscard]] std::string_view source_archive_suffix(std::string_view filename);

/// @brief Returns a package or file name without its version.
/// @param name Name such as `GLib-2.82.5`, the stem `glib-2.82.5` of an archive, or
///        `QMPlay2-src-24.06.16`.
/// @return The part before the first `-` or `_` that a digit follows (`GLib`, `glib`,
///         `QMPlay2-src`), without surrounding white space; the whole name, trimmed, when no
///         version follows.
/// @throws None.
[[nodiscard]] std::string_view versionless_name(std::string_view name);

/// @brief Ranks source archive suffixes for picking one of several files of a release.
///
/// @param suffix Suffix from source_archive_suffix().
/// @return 0 for `.tar.xz` (preferred), growing for `.tar.zst`, `.tar.bz2`, `.tar.lz`,
///         `.tar.lzma`, `.txz`, `.tbz2`, `.tar.gz`, `.tgz`, `.zip`, and `.tar`; a large
///         number for anything else.
/// @throws None.
[[nodiscard]] int source_archive_rank(std::string_view suffix);

/// @brief Tells whether a name is nothing but an archive suffix, case ignored.
///
/// @details Such a name (`.tar.xz`) is an ending, not a file name for the sources
/// directory; `source_archive_suffix()` cannot see it, because it requires a stem.
///
/// @param filename Candidate file name.
/// @return True for exactly one of the archive suffixes.
/// @throws None.
[[nodiscard]] bool is_bare_archive_suffix(std::string_view filename);

/// @brief Tells whether a name is safe as a single file name in the sources directory.
///
/// @details The one predicate every layer uses: a name that is only an archive suffix
/// (is_bare_archive_suffix()) has no stem, so its tree would be the sources directory
/// itself. The recipe reader refuses such a name when the file is read, and the
/// runner (`runner::is_safe_source_filename()`, an alias of this predicate) refuses
/// it again before a build, so the two checks agree by construction.
///
/// @param filename Candidate file name.
/// @return False for an empty name, `.`, a name containing `..`, `/`, `\\`, or a NUL
///         byte, and for a name that is only an archive suffix.
/// @throws None.
[[nodiscard]] bool is_safe_source_filename(std::string_view filename);

/// @brief Reads the version out of a tag or file name with a user's pattern.
///
/// @details The pattern (ECMAScript syntax) must match the whole @p text; its first
/// capture group is the version.
///
/// @param text Tag or file name.
/// @param pattern Pattern with at least one capture group.
/// @return The captured version, or no value when the pattern does not match or the
///         group is empty.
/// @throws std::regex_error If the pattern is invalid.
[[nodiscard]] std::optional<std::string> version_from_pattern(std::string_view text,
                                                              std::string_view pattern);

/// @brief Checks a user's version pattern.
/// @param pattern Pattern from a recipe.
/// @return Empty when the pattern compiles and has a capture group; otherwise the reason.
/// @throws None.
[[nodiscard]] std::string version_pattern_problem(std::string_view pattern);

} // namespace alfs::core
