#include "alfs/runner/OwnershipMap.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/SafeFile.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cerrno>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief File name of the checkpoint that names the rootfs a logs directory belongs to.
constexpr std::string_view kCheckpointName = "build-state.json";

/// @brief Returns the directory of the map below a rootfs (`var/lib/alfs`).
/// @return Relative path of the directory.
/// @throws std::bad_alloc If memory runs out.
std::filesystem::path map_directory()
{
    return std::filesystem::path(kOwnershipMapPath).parent_path();
}

/// @brief Returns the map's file name in its directory (`ownership-map.tsv`).
/// @return The file name.
/// @throws std::bad_alloc If memory runs out.
std::string map_file_name()
{
    return std::filesystem::path(kOwnershipMapPath).filename().string();
}

/// @brief Describes an entry on the way to the map that has the wrong type.
///
/// @param parent Open directory holding the entry.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for the message.
/// @param expected What the entry must be, with its article ("a directory").
/// @return The message; a symbolic link is named as such.
/// @throws std::bad_alloc If memory runs out.
std::string wrong_type_message(int parent, const std::string &name,
                               const std::filesystem::path &path, std::string_view expected)
{
    struct stat status{};
    if (::fstatat(parent, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISLNK(status.st_mode))
    {
        return path.string() +
               " is a symbolic link, which a build step may have put in its place; alfs-next "
               "does not follow it out of the root filesystem. Make it " +
               std::string(expected) + " again.";
    }
    return path.string() + " is not " + std::string(expected) + ".";
}

/// @brief Opens a directory, creating it when missing, without following a link at its name.
///
/// @param parent Open directory holding the entry.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for messages.
/// @return The open directory.
/// @throws std::runtime_error If the entry is a symbolic link or not a directory, or it cannot
///     be created or opened.
core::FileDescriptor open_real_directory(int parent, const std::string &name,
                                         const std::filesystem::path &path)
{
    // mkdirat() never follows a link at the name: an existing entry of any type gives EEXIST.
    if (::mkdirat(parent, name.c_str(), 0777) != 0 && errno != EEXIST)
        throw std::runtime_error("Unable to create " + path.string() + ": " +
                                 core::errno_text(errno));
    const int descriptor =
        ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor >= 0)
        return core::FileDescriptor(descriptor);
    const int error = errno;
    if (error == ELOOP || error == ENOTDIR)
        throw std::runtime_error(wrong_type_message(parent, name, path, "a directory"));
    throw std::runtime_error("Unable to open " + path.string() + ": " + core::errno_text(error));
}

/// @brief Opens the map's directory below a rootfs without following any link, creating the
/// missing directories.
///
/// @param rootfs Target rootfs.
/// @return The open directory (`<rootfs>/var/lib/alfs`).
/// @throws std::runtime_error If the rootfs cannot be opened, or a component is a symbolic
///     link, not a directory, or cannot be created.
core::FileDescriptor open_map_directory(const std::filesystem::path &rootfs)
{
    core::FileDescriptor directory(::open(rootfs.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory)
        throw std::runtime_error("Unable to open the root filesystem " + rootfs.string() + ": " +
                                 core::errno_text(errno));
    std::filesystem::path path = rootfs;
    for (const std::filesystem::path &component : map_directory())
    {
        path /= component;
        directory = open_real_directory(directory.get(), component.string(), path);
    }
    return directory;
}

/// @brief Reads a whole open file.
///
/// @param descriptor Open regular file, positioned at its start.
/// @param path Host path of the file, for messages.
/// @return The contents.
/// @throws std::runtime_error If reading fails.
std::string read_all(int descriptor, const std::filesystem::path &path)
{
    std::string text;
    std::array<char, 65536> buffer{};
    for (;;)
    {
        const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
        if (count == 0)
            return text;
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("Unable to read the ownership map " + path.string() + ": " +
                                     core::errno_text(errno));
        }
        text.append(buffer.data(), static_cast<std::size_t>(count));
    }
}

/// @brief Tells whether a rootfs is an existing build: it holds the installed-package database.
///
/// @param rootfs Target rootfs; the lookup resolves inside it.
/// @return True when `var/lib/alfs/installed.json` is a regular file.
/// @throws std::runtime_error If `var/lib/alfs` cannot be looked up.
bool holds_installed_database(const std::filesystem::path &rootfs)
{
    const core::FileDescriptor state = core::open_directory_in_root(rootfs, map_directory(), false);
    if (!state)
        return false;
    struct stat status{};
    return ::fstatat(state.get(), "installed.json", &status, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISREG(status.st_mode);
}

/// @brief Tells whether a build checkpoint names a rootfs.
///
/// @details The checkpoint is a file people may edit, so anything unreadable, malformed, or
/// missing counts as naming another rootfs. The recorded path names this rootfs when both
/// resolve to the same directory, links included.
///
/// @param checkpoint Path of `build-state.json`.
/// @param rootfs Target rootfs.
/// @return True when the checkpoint's `rootfs` is @p rootfs.
/// @throws std::bad_alloc If memory runs out.
bool checkpoint_names_rootfs(const std::filesystem::path &checkpoint,
                             const std::filesystem::path &rootfs)
{
    std::optional<std::string> text;
    try
    {
        text = core::read_regular_file(checkpoint);
    }
    catch (const std::runtime_error &)
    {
        return false;
    }
    if (!text)
        return false;
    const nlohmann::json state = nlohmann::json::parse(*text, nullptr, false);
    if (state.is_discarded() || !state.is_object())
        return false;
    const std::string recorded = core::json_string(state, "rootfs");
    if (recorded.empty())
        return false;
    std::error_code error;
    return std::filesystem::equivalent(recorded, rootfs, error) && !error;
}
} // namespace

std::filesystem::path prepare_ownership_map(const std::filesystem::path &rootfs)
{
    const core::FileDescriptor directory = open_map_directory(rootfs);
    const std::string name = map_file_name();
    const std::filesystem::path path = rootfs / kOwnershipMapPath;
    // O_NONBLOCK: a FIFO in the map's place fails (ENXIO) instead of blocking the build.
    const int descriptor = ::openat(
        directory.get(), name.c_str(),
        O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (descriptor < 0)
    {
        const int error = errno;
        if (error == ELOOP || error == EISDIR || error == ENXIO)
            throw std::runtime_error(
                wrong_type_message(directory.get(), name, path, "a regular file"));
        throw std::runtime_error("Unable to open the ownership map " + path.string() + ": " +
                                 core::errno_text(error));
    }
    const core::FileDescriptor map(descriptor);
    struct stat status{};
    if (::fstat(map.get(), &status) != 0)
        throw std::runtime_error("Unable to inspect the ownership map " + path.string() + ": " +
                                 core::errno_text(errno));
    if (!S_ISREG(status.st_mode))
        throw std::runtime_error(path.string() + " is not a regular file.");
    if (::fchmod(map.get(), S_IRUSR | S_IWUSR) != 0)
        throw std::runtime_error("Unable to restrict the ownership map " + path.string() + ": " +
                                 core::errno_text(errno));
    return path;
}

bool has_ownership_map(const std::filesystem::path &rootfs)
{
    const core::FileDescriptor directory =
        core::open_directory_in_root(rootfs, map_directory(), false);
    if (!directory)
        return false;
    struct stat status{};
    if (::fstatat(directory.get(), map_file_name().c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
        return true;
    if (const int error = errno; error != ENOENT)
        throw std::runtime_error("Unable to inspect the ownership map " +
                                 (rootfs / kOwnershipMapPath).string() + ": " +
                                 core::errno_text(error));
    return false;
}

std::optional<std::string> read_ownership_map(const std::filesystem::path &rootfs)
{
    const core::FileDescriptor directory =
        core::open_directory_in_root(rootfs, map_directory(), false);
    if (!directory)
        return std::nullopt;
    const std::string name = map_file_name();
    const std::filesystem::path path = rootfs / kOwnershipMapPath;
    const int descriptor =
        ::openat(directory.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0)
    {
        const int error = errno;
        if (error == ENOENT)
            return std::nullopt;
        if (error == ELOOP)
            throw std::runtime_error(
                wrong_type_message(directory.get(), name, path, "a regular file"));
        throw std::runtime_error("Unable to read the ownership map " + path.string() + ": " +
                                 core::errno_text(error));
    }
    const core::FileDescriptor map(descriptor);
    struct stat status{};
    if (::fstat(map.get(), &status) != 0)
        throw std::runtime_error("Unable to inspect the ownership map " + path.string() + ": " +
                                 core::errno_text(errno));
    if (!S_ISREG(status.st_mode))
        throw std::runtime_error(path.string() + " is not a regular file.");
    return read_all(map.get(), path);
}

OwnershipMapAdoption ensure_ownership_map(const std::filesystem::path &rootfs,
                                          const std::filesystem::path &log_dir)
{
    const core::FileDescriptor directory = open_map_directory(rootfs);
    const std::string name = map_file_name();
    struct stat status{};
    if (::fstatat(directory.get(), name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
    {
        // Checks that the map is a regular file and keeps its rows.
        (void)prepare_ownership_map(rootfs);
        return OwnershipMapAdoption::Present;
    }
    if (const int error = errno; error != ENOENT)
        throw std::runtime_error("Unable to inspect the ownership map " +
                                 (rootfs / kOwnershipMapPath).string() + ": " +
                                 core::errno_text(error));

    bool legacy_present = false;
    bool legacy_movable = false;
    if (!log_dir.empty())
    {
        const std::filesystem::path legacy = log_dir / kLegacyOwnershipMapName;
        std::error_code error;
        legacy_present = std::filesystem::symlink_status(legacy, error).type() !=
                         std::filesystem::file_type::not_found;
        // The logs directory is the user's own: a link at the map's name is followed there.
        legacy_movable = legacy_present && std::filesystem::is_regular_file(legacy, error) &&
                         holds_installed_database(rootfs) &&
                         checkpoint_names_rootfs(log_dir / kCheckpointName, rootfs);
        if (legacy_movable)
        {
            core::copy_file_atomically(legacy, rootfs / kOwnershipMapPath, rootfs,
                                       S_IRUSR | S_IWUSR);
            if (!std::filesystem::remove(legacy, error) && error)
                throw std::runtime_error("The ownership map was copied into " +
                                         (rootfs / kOwnershipMapPath).string() +
                                         ", but the old copy " + legacy.string() +
                                         " cannot be removed: " + error.message() +
                                         ". Remove it; it is no longer read.");
            return OwnershipMapAdoption::Moved;
        }
    }
    (void)prepare_ownership_map(rootfs);
    return legacy_present ? OwnershipMapAdoption::CreatedBesideLegacy
                          : OwnershipMapAdoption::Created;
}
} // namespace alfs::runner
