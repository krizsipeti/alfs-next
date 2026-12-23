#pragma once

/// @file SafeFile.hpp
/// @brief Durable, symlink-safe file writes, optionally confined to a root directory.
///
/// @details alfs-next writes its state (checkpoints, the installed-package
/// database, manifests, generated configuration) from the host, often into a
/// target root filesystem that sandboxed build commands could change. These
/// helpers never follow a symbolic link at the file being written, never use a
/// predictable temporary name, and flush data and directory to disk before
/// they return. Given a root, every path component is resolved as if that root
/// were `/` (`openat2` with `RESOLVE_IN_ROOT`), so a symbolic link planted in
/// the target can never lead a write outside it. Where a host path must name
/// exactly the directory alfs-next checked, because Bubblewrap mounts by it,
/// open_directory_no_follow() refuses such a link instead.

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <sys/types.h>

namespace alfs::core
{
/// @brief Owns a file descriptor and closes it when destroyed.
class FileDescriptor
{
public:
    /// @brief Creates an empty (invalid) descriptor.
    /// @throws None.
    FileDescriptor() noexcept = default;

    /// @brief Takes ownership of an open descriptor.
    /// @param fd Descriptor to own, or -1.
    /// @throws None.
    explicit FileDescriptor(int fd) noexcept
        : fd_(fd)
    {
    }

    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;

    /// @brief Moves ownership from another object.
    /// @param other Source; left empty.
    /// @throws None.
    FileDescriptor(FileDescriptor &&other) noexcept
        : fd_(other.fd_)
    {
        other.fd_ = -1;
    }

    /// @brief Moves ownership from another object, closing the current descriptor.
    /// @param other Source; left empty.
    /// @return This object.
    /// @throws None.
    FileDescriptor &operator=(FileDescriptor &&other) noexcept;

    /// @brief Closes the descriptor.
    /// @throws None.
    ~FileDescriptor();

    /// @brief Returns the descriptor.
    /// @return Descriptor number, or -1 when empty.
    /// @throws None.
    [[nodiscard]] int get() const noexcept { return fd_; }

    /// @brief Tells whether a descriptor is held.
    /// @return True for a valid descriptor.
    /// @throws None.
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

private:
    int fd_ = -1;
};

/// @brief Opens a directory below a root, resolving the path as if the root were `/`.
///
/// @details Symbolic links, absolute ones included, and `..` are resolved
/// inside @p root. Where `openat2` is unavailable (kernels before 5.6, some
/// seccomp filters), no symbolic link is followed at all.
///
/// @param root Directory that confines the lookup.
/// @param relative Directory below @p root; a leading `/` is ignored, `..` is refused.
/// @param create Whether missing directories, @p root included, are created (mode 0777
///     less the umask).
/// @return The open directory, or an empty object when it (or @p root) does not exist
///     and @p create is false.
/// @throws std::runtime_error If the path is invalid or a lookup fails otherwise.
[[nodiscard]] FileDescriptor open_directory_in_root(const std::filesystem::path &root,
                                                    const std::filesystem::path &relative,
                                                    bool create);

/// @brief Opens an entry below a root as a chroot into the root sees it, following its
///        symbolic links inside the root.
///
/// @details Every name, the last one included, resolves as if @p root were `/` (`openat2`
/// with `RESOLVE_IN_ROOT`): a relative link from its own directory, an absolute one from
/// @p root, and `..` never above @p root, so a link that a build step planted never leads the
/// lookup onto the host. Without `openat2` (kernels before 5.6, some seccomp filters) the same
/// resolution is done one name at a time, reading each link (at most 40), and an entry swapped
/// for a link meanwhile is not followed. The descriptor is an `O_PATH` one: it tells the
/// entry's type (`fstat()`), and a directory's serves to look up or open its entries; it needs
/// no permission on the entry itself.
///
/// @param root Directory to treat as `/`, such as a target rootfs; it is the caller's own
///     path, so a link leading to it is followed.
/// @param relative Path below @p root; `/` and `.` parts are skipped, `..` is refused.
/// @return The entry (@p root itself for an empty @p relative), or an empty object when
///     @p root or the entry is missing, a name on the way is not a directory, or the links
///     loop.
/// @throws std::runtime_error If @p relative holds `..`, or a lookup fails otherwise, for
///     example for want of permission.
[[nodiscard]] FileDescriptor open_path_in_root(const std::filesystem::path &root,
                                               const std::filesystem::path &relative);

/// @brief Describes an entry that is not of the type alfs-next needs, naming a symbolic link
///        as one.
///
/// @details Build steps run as root in a target rootfs and can put a symbolic link in place of
/// any directory or file there to lead alfs-next's host-side work out of it; the message says
/// so, and how to repair it.
///
/// @param directory Open directory holding the entry.
/// @param name Entry name in @p directory.
/// @param path Host path of the entry, for the message.
/// @param expected What the entry must be, with its article ("a directory", "a regular file").
/// @return `<path> is a symbolic link, which a build step may have put in its place; alfs-next
///     does not follow it out of the root filesystem. Make it <expected> again.` for a link,
///     else `<path> is not <expected>.`
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string wrong_type_message(int directory, const std::string &name,
                                             const std::filesystem::path &path,
                                             std::string_view expected);

/// @brief How open_directory_no_follow() treats the directories on its way.
struct NoFollowWalk
{
    /// @brief Whether missing directories are created (mode 0777 less the umask); without it, a
    ///     missing one ends the walk with an empty result.
    bool create = false;
    /// @brief Whether the descriptors are `O_PATH` ones: they need no read permission, and they
    ///     serve to check a directory and to look up, create, or remove entries in it (a mount
    ///     point may be unreadable), but not to list it.
    bool path_only = false;
};

/// @brief Opens a directory below a root one name at a time, refusing any symbolic link on the
///        way.
///
/// @details Build steps run as root in a target rootfs and can put a symbolic link in place of
/// any directory there. Bubblewrap mounts over a destination by its host path and follows the
/// links on the way, so a directory that alfs-next checks, creates, or hands to Bubblewrap must
/// be the one its host path names: here a link is refused, where open_directory_in_root()
/// resolves it inside the root. Each name below @p root is made with `mkdirat()` when
/// @p walk creates (an entry of any type that is already there is left as it is), then opened
/// with `openat(O_DIRECTORY | O_NOFOLLOW)`: a symbolic link or another file in place of a
/// directory is refused with wrong_type_message(). @p root itself is the caller's own path,
/// not something inside the target, so a link leading to it is followed.
///
/// @param root Directory the walk starts at, such as a target rootfs.
/// @param relative Directories below @p root; `/` and `.` parts are skipped, `..` is refused.
/// @param walk Whether missing directories, @p root included, are created, and whether the
///     descriptors are `O_PATH` ones (else `O_RDONLY`, @p root's too).
/// @return The open directory (@p root itself for an empty @p relative), or an empty object
///     when @p walk does not create and @p root or a directory below it is missing.
/// @throws std::runtime_error If @p relative holds `..`, a name on the way is a symbolic link
///     or not a directory, or a directory cannot be created or opened.
/// @throws std::filesystem::filesystem_error If @p root is missing and cannot be created.
[[nodiscard]] FileDescriptor open_directory_no_follow(const std::filesystem::path &root,
                                                      const std::filesystem::path &relative,
                                                      NoFollowWalk walk);

/// @brief Opens a directory below an open directory one name at a time, refusing any symbolic
///        link on the way (see the overload that starts at a path).
///
/// @param directory Open directory the walk starts at, of either descriptor kind.
/// @param directory_path Its host path, for messages.
/// @param relative Directories below @p directory; `/` and `.` parts are skipped, `..` is
///     refused.
/// @param walk Whether missing directories are created, and whether the descriptors are
///     `O_PATH` ones (else `O_RDONLY`).
/// @return The open directory (@p directory opened again for an empty @p relative), or an empty
///     object when @p walk does not create and a directory below @p directory is missing.
/// @throws std::runtime_error If @p relative holds `..`, a name on the way is a symbolic link
///     or not a directory, or a directory cannot be created or opened.
[[nodiscard]] FileDescriptor open_directory_no_follow(int directory,
                                                      const std::filesystem::path &directory_path,
                                                      const std::filesystem::path &relative,
                                                      NoFollowWalk walk);

/// @brief Removes regular files with an extension from a directory tree, inside a root.
///
/// @details Every directory is opened relative to @p root and resolved as if
/// the root were `/` (see open_directory_in_root()), and the walk never
/// follows a symbolic link at an entry name. A link planted in an intermediate
/// directory (`usr/local -> /`) or at a directory inside the tree therefore
/// never leads a removal outside the root, while links that stay inside the
/// root are resolved as the chroot would resolve them. The start directory may
/// be missing or not a directory: then nothing is removed.
///
/// @param root Directory that confines every lookup, such as a target rootfs.
/// @param relative Start directory below @p root; a leading `/` is ignored, `..` is refused.
/// @param extension File-name suffix to remove, such as `.la`.
/// @param keep When set, a file for which it returns true is kept; it receives
///     the file's path below @p root.
/// @return Number of files removed.
/// @throws std::runtime_error If a directory cannot be read or a file cannot be removed.
std::size_t remove_regular_files_in_tree(const std::filesystem::path &root,
                                         const std::filesystem::path &relative,
                                         std::string_view extension,
                                         const std::function<bool(std::string_view)> &keep = {});

/// @brief Replaces a file with a copy of another file in one durable step.
///
/// @details The source is read from the host; @p path is written as
/// write_file_atomically() does, so neither a symbolic link at the file nor one
/// in an intermediate directory of the target leads the copy onto a host file.
///
/// @param source Regular file to copy; a link at its name is followed (it is
///     the caller's own file, not something inside the target).
/// @param path File to replace, below @p root when it is set.
/// @param root When not empty, a directory containing @p path that confines every lookup.
/// @param mode When set, the permission bits of the new file (see write_file_atomically()).
/// @throws std::runtime_error If the source is not a regular file or cannot be read,
///     or the file cannot be written.
void copy_file_atomically(const std::filesystem::path &source, const std::filesystem::path &path,
                          const std::filesystem::path &root = {},
                          std::optional<mode_t> mode = std::nullopt);

/// @brief Replaces a file with new contents in one durable step.
///
/// @details The text goes to a new file with a random name in the same
/// directory (created exclusively, never through a link), is flushed to disk,
/// and is renamed over @p path; then the directory is flushed. A crash leaves
/// the old file or the new one, never a truncated one. A symbolic link at
/// @p path is replaced, not followed. Without @p mode, an existing regular
/// file keeps its permission bits and a new file gets 0666 less the umask.
/// Missing parent directories are created.
///
/// @param path File to replace.
/// @param contents Complete new contents.
/// @param root When not empty, a directory containing @p path that confines
///     every lookup (see open_directory_in_root()).
/// @param mode When set, the permission bits of the new file, whatever the old
///     file's mode and the umask (0600 for a file that holds secrets). The
///     temporary file is created with them, so the contents are never readable
///     by anyone else meanwhile.
/// @throws std::runtime_error If any step fails; the old file is then unchanged.
void write_file_atomically(const std::filesystem::path &path, std::string_view contents,
                           const std::filesystem::path &root = {},
                           std::optional<mode_t> mode = std::nullopt);

/// @brief Creates a file with the given contents unless something already exists there.
///
/// @details Same durability as write_file_atomically(); the new file appears
/// complete or not at all. A dangling symbolic link counts as existing.
///
/// @param path File to create.
/// @param contents Contents of the new file.
/// @param root When not empty, a directory containing @p path that confines every lookup.
/// @return True when the file was created, false when an entry already existed.
/// @throws std::runtime_error If the file cannot be created.
bool create_file_exclusively(const std::filesystem::path &path, std::string_view contents,
                             const std::filesystem::path &root = {});

/// @brief Reads a regular file without following a symbolic link at its name.
///
/// @param path File to read.
/// @param root When not empty, a directory containing @p path that confines every lookup.
/// @return The contents, or no value when nothing, or no regular file, is at @p path.
/// @throws std::runtime_error If the file exists but cannot be read.
[[nodiscard]] std::optional<std::string> read_regular_file(const std::filesystem::path &path,
                                                           const std::filesystem::path &root = {});
} // namespace alfs::core
