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
/// the target can never lead a write outside it.

#include <filesystem>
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
