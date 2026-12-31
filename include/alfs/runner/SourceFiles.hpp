#pragma once

#include "alfs/core/SourceArtifact.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Artifacts that name the same file (one book entry may repeat in several nodes).
using ArtifactGroup = std::vector<const core::SourceArtifact *>;

/// @brief Artifacts grouped by their file name.
using ArtifactGroups = std::map<std::string, ArtifactGroup>;

/// @brief Computes the hexadecimal digest of a file with OpenSSL.
///
/// @details Only a regular file is hashed (a symbolic link is followed to
/// it). A directory, FIFO, socket, or device is refused rather than read, so
/// the result never depends on what the standard library or the device makes
/// of reading one: no data, or data without end.
///
/// @param path File to hash.
/// @param algorithm `sha256` or `md5`, in any case.
/// @return Lowercase hexadecimal digest.
/// @throws std::runtime_error If the algorithm is unsupported, or the file cannot be
///         opened, is not a regular file, or cannot be read.
[[nodiscard]] std::string file_digest(const std::filesystem::path &path,
                                      std::string_view algorithm);

/// @brief Tells whether an artifact file name is safe as a source file name: a single
///        path component that is more than an archive suffix.
///
/// @details An alias of core::is_safe_source_filename(), so the check a recipe gets
/// when its file is read and the check before a build cannot disagree. A name that
/// is only an archive suffix (`.zip`, `.TAR.GZ`, see core::is_bare_archive_suffix())
/// has an empty archive_stem(), so its tree would be the sources directory itself:
/// extracting an archive without a single top directory first empties that
/// directory, the archive included, and a finished package removes its tree.
///
/// @param filename Name from the plan.
/// @return False for an empty name, `.`, a name containing `..`, `/`, `\`, or a NUL byte,
///         and for a name that is only an archive suffix.
/// @throws None.
[[nodiscard]] bool is_safe_source_filename(std::string_view filename);

/// @brief Explains why a local file cannot serve as the source of its artifacts.
///
/// @details A zero-byte file is never usable, even when no artifact records a
/// checksum: it is what an interrupted copy or an empty HTTP body leaves behind.
/// Every artifact of the group with a checksum must match.
///
/// @param group Artifacts that share the file name.
/// @param path Local file to check.
/// @return Empty when the file is usable; otherwise the reason it is not.
/// @throws std::runtime_error If a checksum algorithm is unsupported or the file cannot be read.
[[nodiscard]] std::string source_file_problem(const ArtifactGroup &group,
                                              const std::filesystem::path &path);

/// @brief Describes what nobody verified about a downloaded source file.
///
/// @details A file whose artifacts record no checksum (BLFS patches, Python
/// modules, `certdata.txt`) is accepted when it is not empty, so its content
/// is unverified; over plain `http://` or `ftp://` anyone on the path could
/// also have changed it. A file with a checksum gives no warning, whatever
/// the transport, since the checksum catches a changed file.
///
/// @param filename Artifact file name.
/// @param group Artifacts sharing the file name.
/// @param served_url URL that served the file, after redirects; may be empty.
/// @return Warning text, or empty when a checksum verified the file.
/// @throws None.
[[nodiscard]] std::string unverified_source_warning(std::string_view filename,
                                                    const ArtifactGroup &group,
                                                    std::string_view served_url);

/// @brief Groups artifacts by file name, keeping every checksum and URL of a name.
/// @param artifacts Artifacts in plan order; entries without a file name are skipped.
/// @param[in,out] groups Groups to extend.
/// @throws None.
void add_artifact_groups(const std::vector<core::SourceArtifact> &artifacts,
                         ArtifactGroups &groups);

/// @brief Gives the download URL of a group: the first artifact that has one.
/// @param group Artifacts sharing a file name.
/// @return The URL, or empty when no artifact has one.
/// @throws None.
[[nodiscard]] std::string group_url(const ArtifactGroup &group);

/// @brief Gives a temporary path beside a file that no other thread or process uses.
/// @param destination Final path.
/// @param tag Middle part of the name, such as `part` or `tmp`.
/// @return `<destination>.<tag>-<pid>-<sequence>`.
/// @throws None.
[[nodiscard]] std::filesystem::path unique_sibling_path(const std::filesystem::path &destination,
                                                        std::string_view tag);

/// @brief Copies a file through a unique temporary sibling and renames it into place.
/// @param source Existing file.
/// @param destination Final path, replaced atomically.
/// @throws std::runtime_error If copying or renaming fails; the temporary file is removed.
void copy_file_atomically(const std::filesystem::path &source,
                          const std::filesystem::path &destination);
} // namespace alfs::runner
