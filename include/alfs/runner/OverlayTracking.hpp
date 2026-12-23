#pragma once
#include "alfs/runner/NamespaceJail.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief How installed files of a package are tracked.
///
/// @details Overlay: the package's chroot steps run on an overlay whose
/// upper layer receives every write; the upper layer is then merged into
/// the rootfs, and exactly the merged paths form the manifest. Snapshot:
/// the rootfs is walked before and after the package and compared. Auto
/// uses overlays when the kernel and bubblewrap support them (checked once
/// per run) and snapshots otherwise.
enum class TrackingMethod
{
    Auto,
    Overlay,
    Snapshot
};

/// @brief Parses "auto", "overlay", or "snapshot".
/// @param text Method name.
/// @return Parsed method.
/// @throws std::runtime_error For any other value.
[[nodiscard]] TrackingMethod parse_tracking_method(std::string_view text);

/// @brief Returns the lower-case method name.
/// @param method Tracking method.
/// @return "auto", "overlay", or "snapshot".
/// @throws None.
[[nodiscard]] std::string_view tracking_method_name(TrackingMethod method);

/// @brief Lists mount points below a rootfs that need their own overlay.
///
/// @details An overlay only covers the filesystem of its lower directory,
/// so separately mounted system trees below the rootfs (for example
/// /boot, /var, or /usr) get an overlay of their own. Only mounts below
/// /usr, /opt, /etc, /var, /boot, /srv, and the /bin, /sbin, and /lib*
/// trees are layered; other mounts (/home, /media, /mnt, pseudo
/// filesystems) are not, and the sandbox sees their empty mount points.
/// /var/tmp, /var/lib/alfs, and @p sources are never layered.
///
/// @param rootfs Canonical rootfs path on the host.
/// @param sources Host sources directory (never layered).
/// @param mountinfo Contents of /proc/self/mountinfo.
/// @return In-root mount points ("/boot"), parents first.
/// @throws None.
[[nodiscard]] std::vector<std::string> overlay_submount_points(const std::filesystem::path &rootfs,
                                                               const std::filesystem::path &sources,
                                                               std::string_view mountinfo);

/// @brief Returns the overlay staging directory of one package.
/// @param rootfs Target rootfs.
/// @param node_id Package node identifier.
/// @return `<rootfs>/var/lib/alfs/overlay/<sanitized id>`.
/// @throws None.
[[nodiscard]] std::filesystem::path overlay_staging_directory(const std::filesystem::path &rootfs,
                                                              std::string_view node_id);

/// @brief A path the merge placed into the rootfs.
struct MergedEntry
{
    /// @brief In-root path such as `/usr/bin/foo`.
    std::string path;
    /// @brief True when the rootfs already had an entry of the same kind.
    bool preexisting = false;
};

/// @brief Overlay layers of one package plus its merge journal.
///
/// @details Layout: `<base>/layer-N/{upper,work}` per overlay (layer-0
/// is the rootfs itself) and `<base>/journal.jsonl`, which lists every
/// merged path before it is moved. While `<base>/merging` exists a merge
/// was interrupted; merge() can simply be run again to finish it, and the
/// journal keeps the paths of both attempts until discard().
///
/// The staging directory lies inside the rootfs, where build steps run as
/// root and can put a symbolic link in place of any directory. Every
/// operation therefore reaches it from the rootfs one name at a time
/// without following a link (`var`, `var/lib`, `var/lib/alfs`, `overlay`,
/// the package's directory, and inside it the layers' directories, the
/// journal, and the marker), and checks the way from the rootfs to each
/// layer's mount point the same way. A link that an operation would pass
/// is refused with an error that names it (has_layers() and merge_pending()
/// find nothing behind it instead), and a link that reset_layers() or
/// discard() removes is removed itself, so nothing on the host is created,
/// changed, merged, or removed through one.
class OverlayStaging
{
public:
    /// @brief Describes the staging of one package (creates nothing).
    /// @param base Staging directory (overlay_staging_directory()), below @p rootfs.
    /// @param rootfs Target rootfs (lower layer of layer-0).
    /// @param submounts In-root mount points layered separately.
    OverlayStaging(std::filesystem::path base, std::filesystem::path rootfs,
                   std::vector<std::string> submounts);

    /// @brief Returns the overlay mounts for the sandbox, parents first.
    /// @return One mount per layer.
    /// @throws None.
    [[nodiscard]] std::vector<OverlayMount> mounts() const;

    /// @brief Tells whether upper layers from an earlier run exist.
    /// @return True when every layer's upper directory exists, reached without following a
    ///     symbolic link; false when a link is on the way or in place of one.
    /// @throws None.
    [[nodiscard]] bool has_layers() const;

    /// @brief Tells whether an earlier merge was interrupted.
    /// @return True when the merge marker exists, of any type (merge() refuses one that is no
    ///     regular file); false when a symbolic link is on the way to it.
    /// @throws None.
    [[nodiscard]] bool merge_pending() const;

    /// @brief Drops captured writes and creates empty layers.
    ///
    /// @details The merge journal is kept, so paths installed by an
    /// interrupted earlier attempt stay attributed to the package. A layer
    /// directory that is a symbolic link is removed itself, never followed.
    /// @throws std::runtime_error If directories cannot be removed or created, or a symbolic
    ///     link is on the way to the staging directory or to a layer's mount point.
    void reset_layers();

    /// @brief Creates missing layer directories, keeping existing content.
    /// @throws std::runtime_error If directories cannot be created, or a symbolic link is on
    ///     the way to the staging directory, in place of a layer's directory, upper directory,
    ///     or work directory, or on the way to a layer's mount point.
    void ensure_layers() const;

    /// @brief Moves every captured write into the rootfs.
    ///
    /// @details Whiteouts delete the rootfs entry, opaque directories
    /// drop rootfs children the package did not recreate, directories are
    /// merged recursively with their mode, owner, and times, and files,
    /// symlinks, and special files replace the rootfs entry atomically by
    /// rename (or are copied, keeping hard links, owners, times, and
    /// extended attributes, when the layer is on another filesystem). Directory
    /// attributes are synchronized too, so attributes left only on a
    /// pre-existing lower entry are removed.
    /// Overlay bookkeeping attributes are removed from merged entries.
    ///
    /// @return Every path this package placed, including those of an
    ///         interrupted earlier merge, first record per path.
    /// @throws std::runtime_error If an entry cannot be merged, or a symbolic link is on the
    ///     way to the staging directory, in place of a layer's directory or upper directory,
    ///     the journal, or the marker, or on the way to a layer's mount point.
    std::vector<MergedEntry> merge();

    /// @brief Returns the number of rootfs entries deleted by the last merge.
    /// @return Count of applied whiteouts.
    /// @throws None.
    [[nodiscard]] std::size_t removed_count() const { return removed_; }

    /// @brief Deletes the whole staging directory, journal included.
    ///
    /// @details A symbolic link in the staging directory's own place, or
    /// inside it, is removed itself, never followed.
    /// @throws std::runtime_error If it cannot be removed, or a symbolic link is on the way
    ///     to it.
    void discard();

private:
    std::filesystem::path base_;
    std::filesystem::path rootfs_;
    std::vector<std::string> submounts_;
    std::size_t removed_ = 0;
};

/// @brief Removes a directory tree, first granting the owner access to
///        directories that block removal (such as overlay work dirs).
/// @param path Tree to remove; a missing path is not an error.
/// @throws std::runtime_error If the tree cannot be removed.
void remove_tree_forcibly(const std::filesystem::path &path);

/// @brief Synchronizes the non-overlay extended attributes of one entry.
///
/// @details The source is authoritative: attributes are added or updated, and
/// destination-only non-overlay attributes are removed. Thus a capability or
/// ACL removed from the source does not survive on the destination. Symbolic
/// links are not followed. Overlay bookkeeping attributes are excluded from
/// synchronization and are stripped separately by the overlay merger.
///
/// A destination without extended attribute support is left alone (it cannot
/// keep a stale attribute); a source without it counts as having none. An
/// attribute the destination's file system does not support, or a
/// `security.*`/`trusted.*` one an unprivileged caller may not set, is left
/// out: it is missing, never stale. Any other list, read, set, or remove
/// failure is reported instead of silently keeping outdated security
/// metadata. An attribute that disappears during synchronization (`ENODATA`)
/// is handled as a race, not as a fatal error. The source and destination are
/// temporarily given owner access when needed, including when they are
/// already read-only or unreadable, and their original modes are restored on
/// success or failure. Call this after any chown: the kernel drops
/// `security.capability` when an owner is set.
///
/// @param source Entry whose non-overlay attributes are authoritative.
/// @param destination Entry to synchronize.
/// @throws std::runtime_error If the attribute sets cannot be read or synchronized.
void copy_extended_attributes(const std::filesystem::path &source,
                              const std::filesystem::path &destination);

} // namespace alfs::runner
