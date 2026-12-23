#pragma once

/// @file
/// @brief Internal declarations shared by the OverlayTracking*.cpp files; not installed.

#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/OverlayTracking.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner::detail
{
/// @brief Name prefix of a staging directory's layer directories (`layer-0` is the rootfs).
inline constexpr const char *kLayerPrefix = "layer-";

/// @brief Name of a layer's upper directory, which receives the package's writes.
inline constexpr const char *kUpperDirectory = "upper";

/// @brief Name of a layer's overlay work directory.
inline constexpr const char *kWorkDirectory = "work";

/// @brief Name of the marker that exists while a merge is under way.
inline constexpr const char *kMergeMarker = "merging";

/// @brief Name of the merge journal, one JSON record per merged path.
inline constexpr const char *kMergeJournal = "journal.jsonl";

/// @brief Tells whether @p path equals @p prefix or lies below it (in-root paths).
/// @param path Absolute in-root path.
/// @param prefix Absolute in-root directory.
/// @return True for the directory itself or a descendant.
/// @throws None.
bool same_or_below(std::string_view path, std::string_view prefix);

/// @brief Grants the owner rwx on a directory (we own or are root).
/// @param path Directory.
/// @throws None.
void make_directory_accessible(const std::filesystem::path &path);

/// @brief Returns the name of a layer's directory in the staging directory.
/// @param index Layer number; 0 is the rootfs, the submounts follow.
/// @return `layer-<index>`.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string layer_directory_name(std::size_t index);

/// @brief Describes an entry that has the wrong type, naming a symbolic link as such.
///
/// @param parent Open directory holding the entry.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for the message.
/// @param expected What the entry must be, with its article ("a directory").
/// @return The message.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string wrong_type_message(int parent, const std::string &name,
                                             const std::filesystem::path &path,
                                             std::string_view expected);

/// @brief Opens a directory in an open parent without following a link at its name.
///
/// @param parent Open directory.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for messages.
/// @param create Whether a missing directory is created (mode 0777 less the umask).
/// @return The open directory, or an empty object when it is missing and @p create is false.
/// @throws std::runtime_error If the entry is a symbolic link or not a directory, or it cannot
///     be created or opened.
[[nodiscard]] core::FileDescriptor open_real_directory(int parent, const std::string &name,
                                                       const std::filesystem::path &path,
                                                       bool create);

/// @brief Opens a package's staging directory without following a symbolic link on the way.
///
/// @details The walk starts at the rootfs (a link leading to it is followed: it is the
/// caller's own path) and opens every name below it, the staging directory's own included,
/// with `O_NOFOLLOW | O_DIRECTORY`. Build steps run as root in the rootfs and can put a link
/// in place of `var`, `var/lib`, `var/lib/alfs`, `overlay`, or the package's directory; it is
/// refused, so nothing is created, read, or removed through it on the host. The path names
/// exactly the returned directory afterwards, as long as no build step runs: bwrap mounts the
/// layers below it by that path.
///
/// @param rootfs Target rootfs.
/// @param base Staging directory below @p rootfs (overlay_staging_directory()).
/// @param create Whether missing directories are created, @p rootfs included.
/// @return The open staging directory, or an empty object when it (or a directory on the way)
///     is missing and @p create is false.
/// @throws std::runtime_error If @p base is not below @p rootfs, a name on the way is a
///     symbolic link or not a directory, or a directory cannot be created or opened.
[[nodiscard]] core::FileDescriptor open_staging_directory(const std::filesystem::path &rootfs,
                                                          const std::filesystem::path &base,
                                                          bool create);

/// @brief Opens a regular file of a staging directory without following a link at its name.
///
/// @param directory Open staging directory.
/// @param name File name in @p directory.
/// @param flags Access and creation flags (`O_RDONLY`, or `O_WRONLY` with `O_CREAT`,
///     `O_TRUNC`, `O_APPEND`); `O_NOFOLLOW`, `O_NONBLOCK`, and `O_CLOEXEC` are added, and a
///     new file gets mode 0666 less the umask.
/// @param path Host path of the file, for messages.
/// @return The open file, or an empty object when it is missing and @p flags lack `O_CREAT`.
/// @throws std::runtime_error If a symbolic link or anything but a regular file has the
///     name (a FIFO fails without blocking), or the file cannot be opened.
[[nodiscard]] core::FileDescriptor open_staging_file(int directory, const std::string &name,
                                                     int flags, const std::filesystem::path &path);

/// @brief Checks that no symbolic link is on the way from the rootfs to a layer's mount point.
///
/// @details bwrap mounts the layer over this path, and the merge writes below it, both by its
/// host path. The mount points come from the mount table, so a link there was put in place
/// of a directory afterwards. A missing directory is fine: nothing there can lead elsewhere.
///
/// @param rootfs Target rootfs.
/// @param destination In-root mount point of the layer: `/` or a submount such as `/boot`.
/// @throws std::runtime_error If a directory on the way, or the mount point, is a symbolic
///     link or not a directory, or cannot be looked up.
void check_layer_destination(const std::filesystem::path &rootfs, std::string_view destination);

/// @brief The merge journal of a staging directory, appended to through a descriptor opened
///        without following a link.
///
/// @details Each record is written with its own write() before its path is moved, so an
/// interrupted merge leaves at most a torn last line, which read_merge_journal() skips.
class MergeJournal
{
public:
    /// @brief Opens the journal for appending, creating it.
    /// @param base Open staging directory.
    /// @param base_path Its host path, for messages.
    /// @throws std::runtime_error If a symbolic link or anything but a regular file has the
    ///     journal's name, or it cannot be opened.
    MergeJournal(int base, const std::filesystem::path &base_path);

    /// @brief Appends one record and its line break.
    /// @param record One line of JSON.
    /// @throws std::runtime_error If the record cannot be written.
    void append(std::string record);

private:
    std::filesystem::path path_;
    core::FileDescriptor file_;
};

/// @brief Reads back the paths of a staging directory's merge journal.
///
/// @param base Open staging directory.
/// @param base_path Its host path, for messages.
/// @return Every journaled path, the first record per path; malformed lines (a torn last line
///     of an interrupted merge) are skipped.
/// @throws std::runtime_error If a symbolic link or anything but a regular file has the
///     journal's name, or it cannot be read.
[[nodiscard]] std::vector<MergedEntry> read_merge_journal(int base,
                                                          const std::filesystem::path &base_path);
} // namespace alfs::runner::detail
