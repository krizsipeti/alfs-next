#include "alfs/core/SafeFile.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/Paths.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace alfs::core
{

FileDescriptor &FileDescriptor::operator=(FileDescriptor &&other) noexcept
{
    if (this != &other)
    {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

FileDescriptor::~FileDescriptor()
{
    if (fd_ >= 0)
        ::close(fd_);
}

namespace
{
/// @brief Set once openat2() turned out to be unavailable.
std::atomic<bool> openat2_unavailable{false};

/// @brief Splits a relative path into its names.
/// @param relative Path below a root; `/` and `.` parts are skipped.
/// @return The names, outermost first.
/// @throws std::runtime_error If a part is `..`.
std::vector<std::string> names_of(const std::filesystem::path &relative)
{
    std::vector<std::string> names;
    for (const std::filesystem::path &part : relative)
    {
        const std::string text = part.string();
        if (text.empty() || text == "/" || text == ".")
            continue;
        if (text == "..")
            throw std::runtime_error("Path must not leave its root directory: " +
                                     relative.string());
        names.push_back(text);
    }
    return names;
}

/// @brief Joins names with `/`.
/// @param names Path names.
/// @param count How many leading names to join.
/// @return Relative path text, empty for none.
/// @throws std::bad_alloc If memory runs out.
std::string joined(const std::vector<std::string> &names, std::size_t count)
{
    std::string text;
    for (std::size_t index = 0; index < count; ++index)
    {
        if (!text.empty())
            text += '/';
        text += names[index];
    }
    return text;
}

/// @brief Opens a path below an open root with openat2() and RESOLVE_IN_ROOT.
///
/// @param root_fd Open root directory.
/// @param relative Path below the root.
/// @param flags open() flags.
/// @return New descriptor, or -1 with errno set: ENOSYS when the kernel lacks openat2(),
///     which also sets openat2_unavailable, and EAGAIN when concurrent renames kept making
///     the kernel give up.
/// @throws None.
int openat2_in_root(int root_fd, const std::string &relative, int flags) noexcept
{
    open_how how{};
    how.flags = static_cast<std::uint64_t>(flags);
    how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        const long result = ::syscall(SYS_openat2, root_fd, relative.c_str(), &how, sizeof how);
        if (result >= 0)
            return static_cast<int>(result);
        // EAGAIN: a concurrent rename made the kernel give up; try again.
        if (errno == EAGAIN || errno == EINTR)
            continue;
        if (errno == ENOSYS)
            openat2_unavailable.store(true, std::memory_order_relaxed);
        return -1;
    }
    errno = EAGAIN;
    return -1;
}

/// @brief Opens a directory below an open root as if the root were `/`.
///
/// @details Uses openat2() with RESOLVE_IN_ROOT; without it, walks the names
/// one by one and follows no symbolic link.
///
/// @param root_fd Open root directory.
/// @param names Directory names below the root.
/// @return New descriptor, or -1 with errno set.
/// @throws None.
int open_directory_beneath(int root_fd, const std::vector<std::string> &names) noexcept
{
    if (names.empty())
        return ::fcntl(root_fd, F_DUPFD_CLOEXEC, 0); // NOLINT(cppcoreguidelines-pro-type-vararg)
    std::string relative;
    try
    {
        relative = joined(names, names.size());
    }
    catch (...)
    {
        errno = ENOMEM;
        return -1;
    }
    if (!openat2_unavailable.load(std::memory_order_relaxed))
    {
        const int fd = openat2_in_root(root_fd, relative, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0 || errno != ENOSYS)
            return fd;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
    int current = ::fcntl(root_fd, F_DUPFD_CLOEXEC, 0);
    for (const std::string &name : names)
    {
        if (current < 0)
            return -1;
        const int next =
            ::openat(current, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int error = errno;
        ::close(current);
        errno = error;
        current = next;
    }
    return current;
}

/// @brief Most symbolic links one lookup follows, as in the kernel.
constexpr int kMaxSymbolicLinks = 40;

/// @brief Reads the target of a symbolic link.
/// @param directory Open directory holding the link.
/// @param name Link name in @p directory.
/// @param error Set to the errno of a failure.
/// @return The target, or no value on failure.
/// @throws std::bad_alloc If memory runs out.
std::optional<std::string> read_link_at(int directory, const std::string &name, int &error)
{
    std::string target(256, '\0');
    while (true)
    {
        const ssize_t length = ::readlinkat(directory, name.c_str(), target.data(), target.size());
        if (length < 0)
        {
            error = errno;
            return std::nullopt;
        }
        // A target that fills the buffer may be cut short: read it again into a larger one.
        if (static_cast<std::size_t>(length) < target.size())
        {
            target.resize(static_cast<std::size_t>(length));
            return target;
        }
        target.resize(target.size() * 2);
    }
}

/// @brief Opens a path below an open root as `RESOLVE_IN_ROOT` does, one name at a time, for
///        kernels without openat2().
///
/// @details Each name is looked up without following a link. A link's target takes its place,
/// from the root when it is absolute, and `..` never climbs above the root. An entry is opened
/// with `O_NOFOLLOW`, so one swapped for a link after its lookup is opened itself and leads no
/// further.
///
/// @param root_fd Open root directory.
/// @param names Names below the root.
/// @param error Set to the errno of a failure: ELOOP after kMaxSymbolicLinks links.
/// @return An `O_PATH` descriptor of the entry, or an empty object on failure.
/// @throws std::bad_alloc If memory runs out.
FileDescriptor open_path_beneath_by_names(int root_fd, const std::vector<std::string> &names,
                                          int &error)
{
    std::deque<std::string> pending(names.begin(), names.end());
    // The entries from the root down to the current one; the root itself is not among them.
    std::vector<FileDescriptor> entries;
    int links = 0;
    while (!pending.empty())
    {
        const std::string name = std::move(pending.front());
        pending.pop_front();
        // A part that starts with a slash is the root of an absolute target, never a name:
        // looked up as one, it would leave the root.
        if (name.empty() || name == "." || name.starts_with('/'))
            continue;
        if (name == "..")
        {
            if (!entries.empty())
                entries.pop_back();
            continue;
        }
        const int parent = entries.empty() ? root_fd : entries.back().get();
        struct stat status{};
        if (::fstatat(parent, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0)
        {
            error = errno;
            return {};
        }
        if (S_ISLNK(status.st_mode))
        {
            if (++links > kMaxSymbolicLinks)
            {
                error = ELOOP;
                return {};
            }
            const std::optional<std::string> target = read_link_at(parent, name, error);
            if (!target)
                return {};
            if (target->starts_with('/'))
                entries.clear();
            std::vector<std::string> parts;
            for (const std::filesystem::path &part : std::filesystem::path(*target))
                parts.push_back(part.string());
            pending.insert(pending.begin(), parts.begin(), parts.end());
            continue;
        }
        FileDescriptor entry(::openat(parent, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (!entry)
        {
            error = errno;
            return {};
        }
        entries.push_back(std::move(entry));
    }
    if (!entries.empty())
        return std::move(entries.back());
    FileDescriptor root(::openat(root_fd, ".", O_PATH | O_CLOEXEC));
    if (!root)
        error = errno;
    return root;
}

/// @brief Builds an error for a failed system call.
/// @param what What failed, such as "Cannot write".
/// @param path Path it failed on.
/// @param error Saved errno.
/// @return Exception to throw.
/// @throws std::bad_alloc If memory runs out.
std::runtime_error failure(const std::string &what, const std::filesystem::path &path, int error)
{
    return std::runtime_error(what + " " + path.string() + ": " + errno_text(error));
}

/// @brief Returns six random characters for a temporary file name.
/// @return Letters and digits.
/// @throws None.
std::string random_suffix() noexcept
{
    static constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::array<unsigned char, 6> bytes{};
    if (::getrandom(bytes.data(), bytes.size(), GRND_NONBLOCK) !=
        static_cast<ssize_t>(bytes.size()))
    {
        // Uniqueness, not secrecy, matters here: O_EXCL retries on a clash.
        auto seed =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        seed ^= static_cast<std::uint64_t>(::getpid()) << 32U;
        for (unsigned char &byte : bytes)
        {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            byte = static_cast<unsigned char>(seed >> 56U);
        }
    }
    std::string suffix;
    for (const unsigned char byte : bytes)
        suffix += kAlphabet[byte % kAlphabet.size()];
    return suffix;
}

/// @brief A file's directory, opened, and its name in it.
struct Location
{
    FileDescriptor directory; ///< Open parent directory; empty when it does not exist.
    std::string name;         ///< File name within the directory.
};

/// @brief Opens the directory a file lives in.
/// @param path File path.
/// @param root Confining root, or empty for none.
/// @param create Whether missing directories are created.
/// @return The directory (empty when missing and @p create is false) and the file name.
/// @throws std::runtime_error If the path is invalid or the directory cannot be opened.
Location locate(const std::filesystem::path &path, const std::filesystem::path &root, bool create)
{
    Location location;
    if (root.empty())
    {
        const std::filesystem::path file = normal_path(path);
        location.name = file.filename().string();
        if (location.name.empty() || location.name == "." || location.name == "..")
            throw std::runtime_error("Not a file path: " + path.string());
        const std::filesystem::path parent =
            file.has_parent_path() ? file.parent_path() : std::filesystem::path(".");
        if (create)
            std::filesystem::create_directories(parent);
        const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0)
        {
            const int error = errno;
            if (error == ENOENT && !create)
                return location;
            throw failure("Cannot open directory", parent, error);
        }
        location.directory = FileDescriptor(fd);
        return location;
    }
    const std::filesystem::path base = normal_path(root);
    const std::filesystem::path relative = normal_path(path).lexically_relative(base);
    if (relative.empty() || relative == "." || *relative.begin() == "..")
        throw std::runtime_error("Path " + path.string() + " is not below " + root.string());
    std::vector<std::string> names = names_of(relative);
    if (names.empty())
        throw std::runtime_error("Not a file path: " + path.string());
    location.name = names.back();
    names.pop_back();
    location.directory = open_directory_in_root(base, joined(names, names.size()), create);
    return location;
}

/// @brief Writes all bytes to a descriptor.
/// @param fd Descriptor.
/// @param contents Bytes to write.
/// @return 0, or the errno of the failure.
/// @throws None.
int write_all(int fd, std::string_view contents) noexcept
{
    std::size_t written = 0;
    while (written < contents.size())
    {
        const ssize_t count = ::write(fd, contents.data() + written, contents.size() - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count < 0 ? errno : EIO;
        written += static_cast<std::size_t>(count);
    }
    return 0;
}

/// @brief Reads a whole file from a descriptor.
/// @param fd Descriptor positioned at the start of the file.
/// @param path File path for the message.
/// @return The contents.
/// @throws std::runtime_error If the read fails.
std::string read_all(int fd, const std::filesystem::path &path)
{
    std::string contents;
    std::array<char, 65536> buffer{};
    while (true)
    {
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            throw failure("Cannot read", path, errno);
        if (count == 0)
            return contents;
        contents.append(buffer.data(), static_cast<std::size_t>(count));
    }
}

/// @brief Removes regular files with an extension below an open directory.
///
/// @details Entries are inspected without following a symbolic link and
/// subdirectories are opened with O_NOFOLLOW, so nothing below a link is
/// touched and the tree cannot be left through one.
///
/// @param directory Open directory.
/// @param relative Path of the directory below the root, for messages and the filter.
/// @param extension File-name suffix to remove.
/// @param keep Optional filter; a file it accepts is kept.
/// @return Number of files removed.
/// @throws std::runtime_error If a directory cannot be read or a file cannot be removed.
std::size_t remove_regular_files_beneath(const FileDescriptor &directory,
                                         const std::filesystem::path &relative,
                                         std::string_view extension,
                                         const std::function<bool(std::string_view)> &keep)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
    const int duplicate = ::fcntl(directory.get(), F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0)
        throw failure("Cannot list directory", relative, errno);
    DIR *stream = ::fdopendir(duplicate);
    if (stream == nullptr)
    {
        const int error = errno;
        (void)::close(duplicate);
        throw failure("Cannot list directory", relative, error);
    }
    const auto fail = [&](const std::string &what, const std::filesystem::path &path, int error)
    {
        (void)::closedir(stream);
        return failure(what, path, error);
    };

    std::size_t removed = 0;
    while (true)
    {
        errno = 0;
        // The stream is private, and on Linux (glibc, musl) readdir() keeps its
        // result in the stream's own buffer.
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        const dirent *entry = ::readdir(stream);
        if (entry == nullptr)
        {
            if (errno != 0)
                throw fail("Cannot list directory", relative, errno);
            break;
        }
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const std::filesystem::path child = relative / name;

        struct stat info{};
        if (::fstatat(directory.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
        {
            if (errno == ENOENT)
                continue; // removed meanwhile
            throw fail("Cannot inspect", child, errno);
        }
        if (S_ISDIR(info.st_mode))
        {
            // The entry is a directory: open it, never a link that replaced it.
            const int child_fd = ::openat(directory.get(), name.c_str(),
                                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child_fd < 0)
            {
                if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP)
                    continue; // replaced by a link meanwhile
                throw fail("Cannot open directory", child, errno);
            }
            const FileDescriptor child_directory(child_fd);
            try
            {
                removed += remove_regular_files_beneath(child_directory, child, extension, keep);
            }
            catch (...)
            {
                (void)::closedir(stream);
                throw;
            }
            continue;
        }
        if (!S_ISREG(info.st_mode) || !name.ends_with(extension))
            continue;
        if (keep && keep(child.string()))
            continue;
        if (::unlinkat(directory.get(), name.c_str(), 0) != 0)
        {
            if (errno == ENOENT)
                continue;
            throw fail("Cannot remove", child, errno);
        }
        ++removed;
    }
    (void)::closedir(stream);
    return removed;
}

/// @brief Flushes a directory, so a rename in it survives a crash.
/// @param fd Open directory.
/// @param path Directory path for the message.
/// @throws std::runtime_error If the flush fails.
void flush_directory(int fd, const std::filesystem::path &path)
{
    // Some file systems cannot flush a directory (EINVAL); nothing to wait for there.
    if (::fsync(fd) != 0 && errno != EINVAL && errno != EROFS)
        throw failure("Cannot flush directory of", path, errno);
}

/// @brief Writes a complete file under a random name, then gives it its final name.
/// @param location Directory and final name.
/// @param path Full path, for messages.
/// @param contents File contents.
/// @param replace Whether an existing entry is replaced (else kept, returning false).
/// @param mode Permission bits of the new file, or none for 0666 less the umask (when
///     replacing, an existing regular file's bits).
/// @return True when the file got its name.
/// @throws std::runtime_error If a step fails; the temporary file is removed then.
bool publish(const Location &location, const std::filesystem::path &path, std::string_view contents,
             bool replace, std::optional<mode_t> mode)
{
    const int directory = location.directory.get();
    std::optional<mode_t> final_mode = mode;
    if (replace)
    {
        struct stat existing{};
        if (!final_mode &&
            ::fstatat(directory, location.name.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(existing.st_mode))
            final_mode = existing.st_mode & 07777U;
    }
    else
    {
        struct stat existing{};
        if (::fstatat(directory, location.name.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0)
            return false;
    }

    // Leave room for the prefix and suffix within NAME_MAX.
    const std::string stem = location.name.substr(0, 240);
    std::string temporary;
    FileDescriptor file;
    for (int attempt = 0; attempt < 100 && !file; ++attempt)
    {
        temporary = "." + stem + "." + random_suffix();
        // 0666 less the umask, as for any new file, or the requested mode from
        // the start, so secrets are never more readable; O_EXCL and O_NOFOLLOW
        // refuse whatever someone may have put at the name.
        const int fd =
            ::openat(directory, temporary.c_str(),
                     O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode.value_or(0666));
        if (fd >= 0)
            file = FileDescriptor(fd);
        else if (errno != EEXIST)
            throw failure("Cannot create a temporary file for", path, errno);
    }
    if (!file)
        throw failure("Cannot create a temporary file for", path, EEXIST);

    const auto fail = [&](const std::string &what, int error) -> std::runtime_error
    {
        (void)::unlinkat(directory, temporary.c_str(), 0);
        return failure(what, path, error);
    };
    // Also for a requested mode: the umask may have taken bits from it.
    if (final_mode && ::fchmod(file.get(), *final_mode) != 0)
        throw fail("Cannot set the mode of", errno);
    if (const int error = write_all(file.get(), contents); error != 0)
        throw fail("Cannot write", error);
    if (::fsync(file.get()) != 0)
        throw fail("Cannot flush", errno);
    file = FileDescriptor();

    if (replace)
    {
        if (::renameat(directory, temporary.c_str(), directory, location.name.c_str()) != 0)
            throw fail("Cannot replace", errno);
    }
    else if (::renameat2(directory, temporary.c_str(), directory, location.name.c_str(),
                         RENAME_NOREPLACE) != 0)
    {
        int error = errno;
        if (error == EINVAL || error == ENOSYS)
        {
            // No RENAME_NOREPLACE on this file system: link() refuses an existing name too.
            error = ::linkat(directory, temporary.c_str(), directory, location.name.c_str(), 0) == 0
                        ? 0
                        : errno;
            (void)::unlinkat(directory, temporary.c_str(), 0);
        }
        else
        {
            (void)::unlinkat(directory, temporary.c_str(), 0);
        }
        if (error == EEXIST)
            return false;
        if (error != 0)
            throw failure("Cannot create", path, error);
    }
    flush_directory(directory, path);
    return true;
}

/// @brief Returns the open() flags of a no-follow walk's directories.
/// @param walk The walk.
/// @return `O_PATH` or `O_RDONLY`, with `O_DIRECTORY | O_CLOEXEC`.
/// @throws None.
int walk_flags(NoFollowWalk walk) noexcept
{
    return (walk.path_only ? O_PATH : O_RDONLY) | O_DIRECTORY | O_CLOEXEC;
}

/// @brief Opens one directory of a no-follow walk, creating it first when the walk creates.
/// @param parent Open directory holding the entry.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for messages.
/// @param walk Whether a missing directory is created, and the descriptor kind.
/// @return The open directory, or an empty object when it is missing and @p walk does not
///     create.
/// @throws std::runtime_error If the entry is a symbolic link or not a directory, or it cannot
///     be created or opened.
FileDescriptor open_entry_no_follow(int parent, const std::string &name,
                                    const std::filesystem::path &path, NoFollowWalk walk)
{
    // mkdirat() never follows a link at the name: an existing entry of any type gives EEXIST.
    if (walk.create && ::mkdirat(parent, name.c_str(), 0777) != 0)
    {
        if (const int error = errno; error != EEXIST)
            throw std::runtime_error("Unable to create " + path.string() + ": " +
                                     errno_text(error));
    }
    // With O_DIRECTORY, a symbolic link fails (ELOOP, or ENOTDIR with O_PATH) instead of being
    // opened itself.
    const int descriptor = ::openat(parent, name.c_str(), walk_flags(walk) | O_NOFOLLOW);
    if (descriptor >= 0)
        return FileDescriptor(descriptor);
    const int error = errno;
    if (error == ENOENT && !walk.create)
        return {};
    if (error == ELOOP || error == ENOTDIR)
        throw std::runtime_error(wrong_type_message(parent, name, path, "a directory"));
    throw std::runtime_error("Unable to open " + path.string() + ": " + errno_text(error));
}

/// @brief Opens the directories of a path below an open directory one at a time (see
///        open_directory_no_follow()).
/// @param directory Open directory the walk starts at.
/// @param directory_path Its host path, for messages.
/// @param names Directory names below it, outermost first.
/// @param walk Whether missing directories are created, and the descriptor kind.
/// @return The last directory (@p directory opened again for no names), or an empty object when
///     one is missing and @p walk does not create.
/// @throws std::runtime_error If a name is a symbolic link or not a directory, or a directory
///     cannot be created or opened.
FileDescriptor walk_no_follow(int directory, const std::filesystem::path &directory_path,
                              const std::vector<std::string> &names, NoFollowWalk walk)
{
    if (names.empty())
    {
        const int descriptor = ::openat(directory, ".", walk_flags(walk));
        if (descriptor < 0)
        {
            const int error = errno;
            throw std::runtime_error("Unable to open " + directory_path.string() + ": " +
                                     errno_text(error));
        }
        return FileDescriptor(descriptor);
    }
    FileDescriptor current;
    std::filesystem::path path = directory_path;
    for (const std::string &name : names)
    {
        path /= name;
        current = open_entry_no_follow(current ? current.get() : directory, name, path, walk);
        if (!current)
            return {};
    }
    return current;
}
} // namespace

FileDescriptor open_directory_in_root(const std::filesystem::path &root,
                                      const std::filesystem::path &relative, bool create)
{
    const std::vector<std::string> names = names_of(relative);
    int root_fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0 && errno == ENOENT)
    {
        if (!create)
            return {};
        // The root itself is the caller's own path, not something inside the target.
        std::filesystem::create_directories(root);
        root_fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    if (root_fd < 0)
        throw failure("Cannot open root directory", root, errno);
    const FileDescriptor root_directory(root_fd);

    const int fd = open_directory_beneath(root_fd, names);
    if (fd >= 0)
        return FileDescriptor(fd);
    if (errno != ENOENT)
        throw failure("Cannot open directory", root / relative, errno);
    if (!create)
        return {};

    // Create the missing directories one by one, each in its resolved parent.
    FileDescriptor current(open_directory_beneath(root_fd, {}));
    for (std::size_t count = 1; count <= names.size(); ++count)
    {
        const std::vector<std::string> prefix(names.begin(),
                                              names.begin() + static_cast<std::ptrdiff_t>(count));
        int next = open_directory_beneath(root_fd, prefix);
        if (next < 0 && errno == ENOENT)
        {
            if (::mkdirat(current.get(), names[count - 1].c_str(), 0777) != 0 && errno != EEXIST)
                throw failure("Cannot create directory", root / joined(names, count), errno);
            next = open_directory_beneath(root_fd, prefix);
        }
        if (next < 0)
            throw failure("Cannot open directory", root / joined(names, count), errno);
        current = FileDescriptor(next);
    }
    return current;
}

FileDescriptor open_path_in_root(const std::filesystem::path &root,
                                 const std::filesystem::path &relative)
{
    const std::vector<std::string> names = names_of(relative);
    // The root is the caller's own path, not something inside a target: a link leading to it is
    // followed.
    const FileDescriptor root_directory(::open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!root_directory)
    {
        const int error = errno;
        if (error == ENOENT)
            return {};
        throw failure("Cannot open root directory", root, error);
    }
    FileDescriptor entry;
    int error = ENOSYS;
    if (!openat2_unavailable.load(std::memory_order_relaxed))
    {
        // Without O_NOFOLLOW, a link in the last name is followed too, inside the root.
        const int fd =
            openat2_in_root(root_directory.get(), names.empty() ? "." : joined(names, names.size()),
                            O_PATH | O_CLOEXEC);
        error = fd < 0 ? errno : 0;
        entry = FileDescriptor(fd);
    }
    if (error == ENOSYS)
        entry = open_path_beneath_by_names(root_directory.get(), names, error);
    if (entry)
        return entry;
    if (error == ENOENT || error == ENOTDIR || error == ELOOP)
        return {};
    throw failure("Cannot open", root / relative, error);
}

std::string wrong_type_message(int directory, const std::string &name,
                               const std::filesystem::path &path, std::string_view expected)
{
    struct stat status{};
    if (::fstatat(directory, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISLNK(status.st_mode))
    {
        return path.string() +
               " is a symbolic link, which a build step may have put in its place; alfs-next "
               "does not follow it out of the root filesystem. Make it " +
               std::string(expected) + " again.";
    }
    return path.string() + " is not " + std::string(expected) + ".";
}

FileDescriptor open_directory_no_follow(const std::filesystem::path &root,
                                        const std::filesystem::path &relative, NoFollowWalk walk)
{
    const std::vector<std::string> names = names_of(relative);
    // The root is the caller's own path, not something inside a target: a link leading to it is
    // followed.
    int root_fd = ::open(root.c_str(), walk_flags(walk));
    if (root_fd < 0 && errno == ENOENT)
    {
        if (!walk.create)
            return {};
        std::filesystem::create_directories(root);
        root_fd = ::open(root.c_str(), walk_flags(walk));
    }
    if (root_fd < 0)
    {
        const int error = errno;
        throw std::runtime_error("Unable to open " + root.string() + ": " + errno_text(error));
    }
    FileDescriptor root_directory(root_fd);
    if (names.empty())
        return root_directory;
    return walk_no_follow(root_directory.get(), root, names, walk);
}

FileDescriptor open_directory_no_follow(int directory, const std::filesystem::path &directory_path,
                                        const std::filesystem::path &relative, NoFollowWalk walk)
{
    return walk_no_follow(directory, directory_path, names_of(relative), walk);
}

void write_file_atomically(const std::filesystem::path &path, std::string_view contents,
                           const std::filesystem::path &root, std::optional<mode_t> mode)
{
    const Location location = locate(path, root, true);
    (void)publish(location, path, contents, true, mode);
}

bool create_file_exclusively(const std::filesystem::path &path, std::string_view contents,
                             const std::filesystem::path &root)
{
    const Location location = locate(path, root, true);
    return publish(location, path, contents, false, std::nullopt);
}

std::size_t remove_regular_files_in_tree(const std::filesystem::path &root,
                                         const std::filesystem::path &relative,
                                         std::string_view extension,
                                         const std::function<bool(std::string_view)> &keep)
{
    const std::filesystem::path base = normal_path(root);
    const std::vector<std::string> names = names_of(relative);
    if (names.empty())
        throw std::runtime_error("Not a directory path: " + relative.string());

    const int root_fd = ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0)
    {
        if (errno == ENOENT || errno == ENOTDIR)
            return 0; // no root, nothing to remove
        throw failure("Cannot open root directory", base, errno);
    }
    const FileDescriptor root_directory(root_fd);
    const int fd = open_directory_beneath(root_fd, names);
    if (fd < 0)
    {
        // Nothing to prune: the directory or a parent is missing, or a component
        // is not a directory (a link inside the root leading nowhere, for one).
        if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP)
            return 0;
        throw failure("Cannot open directory", base / relative, errno);
    }
    return remove_regular_files_beneath(
        FileDescriptor(fd), std::filesystem::path(joined(names, names.size())), extension, keep);
}

void copy_file_atomically(const std::filesystem::path &source, const std::filesystem::path &path,
                          const std::filesystem::path &root, std::optional<mode_t> mode)
{
    // The source is the caller's own file outside any target: follow a link at
    // its name, but copy only a regular file. O_NONBLOCK: a FIFO put there must
    // not block the open.
    const int fd = ::open(source.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        throw failure("Cannot read", source, errno);
    const FileDescriptor file(fd);
    struct stat info{};
    if (::fstat(fd, &info) != 0)
        throw failure("Cannot inspect", source, errno);
    if (!S_ISREG(info.st_mode))
        throw std::runtime_error("Not a regular file: " + source.string());
    write_file_atomically(path, read_all(fd, source), root, mode);
}

std::optional<std::string> read_regular_file(const std::filesystem::path &path,
                                             const std::filesystem::path &root)
{
    const Location location = locate(path, root, false);
    if (!location.directory)
        return std::nullopt;
    // O_NONBLOCK: a FIFO at the name must not block the open.
    const int fd = ::openat(location.directory.get(), location.name.c_str(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
    {
        const int error = errno;
        // ELOOP: a symbolic link, which is no regular file.
        if (error == ENOENT || error == ELOOP || error == ENOTDIR || error == ENXIO)
            return std::nullopt;
        throw failure("Cannot read", path, error);
    }
    const FileDescriptor file(fd);
    struct stat info{};
    if (::fstat(fd, &info) != 0)
        throw failure("Cannot inspect", path, errno);
    if (!S_ISREG(info.st_mode))
        return std::nullopt;
    std::string contents;
    std::array<char, 65536> buffer{};
    while (true)
    {
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            throw failure("Cannot read", path, errno);
        if (count == 0)
            break;
        contents.append(buffer.data(), static_cast<std::size_t>(count));
    }
    return contents;
}
} // namespace alfs::core
