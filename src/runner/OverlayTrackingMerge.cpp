#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PendingFile.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "OverlayTrackingDetail.hpp"

namespace alfs::runner
{
using namespace detail;

namespace
{
/// @brief Names of the overlay "whiteout" attributes (privileged and userxattr mounts).
constexpr std::array<const char *, 2> kWhiteoutAttributes = {"trusted.overlay.whiteout",
                                                             "user.overlay.whiteout"};

/// @brief Names of the overlay "opaque directory" attributes.
constexpr std::array<const char *, 2> kOpaqueAttributes = {"trusted.overlay.opaque",
                                                           "user.overlay.opaque"};

/// @brief Tells whether an upper entry is an overlay whiteout.
/// @param path Upper-layer path.
/// @param info lstat() result of @p path.
/// @return True for a 0/0 character device or an attribute whiteout.
/// @throws None.
bool is_whiteout(const std::filesystem::path &path, const struct stat &info)
{
    if (S_ISCHR(info.st_mode) && info.st_rdev == makedev(0, 0))
        return true;
    if (S_ISREG(info.st_mode) && info.st_size == 0)
    {
        for (const char *name : kWhiteoutAttributes)
        {
            if (::lgetxattr(path.c_str(), name, nullptr, 0) >= 0)
                return true;
        }
    }
    return false;
}

/// @brief Tells whether an upper directory hides the lower directory's content.
/// @param path Upper-layer directory.
/// @return True when an opaque attribute is "y".
/// @throws None.
bool is_opaque_directory(const std::filesystem::path &path)
{
    for (const char *name : kOpaqueAttributes)
    {
        std::array<char, 4> value{};
        if (::lgetxattr(path.c_str(), name, value.data(), value.size()) >= 1 && value[0] == 'y')
            return true;
    }
    return false;
}

/// @brief Tells whether an error means that extended attributes are unsupported.
/// @param error Errno from an extended-attribute syscall.
/// @return True for `ENOTSUP` or `EOPNOTSUPP`.
/// @throws None.
bool unsupported_attribute_error(int error)
{
    return error == ENOTSUP || error == EOPNOTSUPP;
}

/// @brief Throws a descriptive error for an extended-attribute syscall failure.
/// @param operation Operation that failed.
/// @param path Entry on which it failed.
/// @param name Attribute name, or empty when listing all attributes.
/// @param error Errno saved immediately after the failed syscall.
/// @throws std::runtime_error Always.
[[noreturn]] void attribute_error(std::string_view operation, const std::filesystem::path &path,
                                  std::string_view name, int error)
{
    if (name.empty())
        throw std::runtime_error(std::format("Unable to {} extended attributes on {}: {}",
                                             operation, path.string(), core::errno_text(error)));
    throw std::runtime_error(std::format("Unable to {} extended attribute '{}' on {}: {}",
                                         operation, name, path.string(), core::errno_text(error)));
}

/// @brief Lists the extended attribute names of a path.
/// @param path Path (symlinks are not followed).
/// @return Attribute names, or nothing when the filesystem does not support them.
/// @throws std::runtime_error If the list cannot be read for another reason.
std::optional<std::vector<std::string>> list_attributes(const std::filesystem::path &path)
{
    for (;;)
    {
        const ssize_t size = ::llistxattr(path.c_str(), nullptr, 0);
        if (size < 0)
        {
            const int error = errno;
            if (error == EINTR)
                continue;
            if (unsupported_attribute_error(error))
                return std::nullopt;
            attribute_error("list", path, {}, error);
        }
        if (size == 0)
            return std::vector<std::string>{};
        std::string buffer(static_cast<std::size_t>(size), '\0');
        const ssize_t read = ::llistxattr(path.c_str(), buffer.data(), buffer.size());
        if (read < 0)
        {
            const int error = errno;
            if (error == EINTR || error == ERANGE)
                continue;
            if (unsupported_attribute_error(error))
                return std::nullopt;
            attribute_error("list", path, {}, error);
        }
        if (read > size)
            continue; // The attribute list grew between the two calls.
        std::vector<std::string> names;
        for (std::size_t start = 0; std::cmp_less(start, read);)
        {
            const std::size_t end = buffer.find('\0', start);
            if (end == std::string::npos || end == start)
                throw std::runtime_error(
                    std::format("Invalid extended attribute list returned for {}", path.string()));
            names.emplace_back(buffer.substr(start, end - start));
            start = end + 1;
        }
        return names;
    }
}

/// @brief Tells whether an attribute is overlay bookkeeping.
/// @param name Attribute name.
/// @return True for trusted.overlay.* and user.overlay.*.
/// @throws None.
bool is_overlay_attribute(std::string_view name)
{
    return name.starts_with("trusted.overlay.") || name.starts_with("user.overlay.");
}

/// @brief Tells whether an attribute the destination cannot take may be left out.
///
/// @details Leaving one out never keeps stale metadata: the attribute is
/// missing, not outdated. The destination's file system may not support the
/// attribute's namespace (`security.selinux` on a FAT ESP), and an
/// unprivileged caller may not set `security.*` or `trusted.*` attributes
/// (`security.capability` needs CAP_SETFCAP) while staging a rootless image.
/// Any other failure, such as a `user.*` attribute refused or no space left,
/// is reported.
///
/// @param name Attribute name.
/// @param error Errno of the failed lsetxattr().
/// @return True when the attribute is skipped.
/// @throws None.
bool skippable_set_error(std::string_view name, int error)
{
    if (unsupported_attribute_error(error))
        return true;
    return error == EPERM && ::geteuid() != 0 &&
           (name.starts_with("security.") || name.starts_with("trusted."));
}

/// @brief Reads one attribute without following a final symbolic link.
/// @param path Entry to read.
/// @param name Attribute name.
/// @return Its value, or nothing when it disappeared before it could be read.
/// @throws std::runtime_error If the attribute cannot be read.
std::optional<std::string> read_attribute(const std::filesystem::path &path,
                                          const std::string &name)
{
    for (;;)
    {
        const ssize_t size = ::lgetxattr(path.c_str(), name.c_str(), nullptr, 0);
        if (size < 0)
        {
            const int error = errno;
            if (error == EINTR)
                continue;
            if (error == ENODATA)
                return std::nullopt;
            attribute_error("read", path, name, error);
        }
        std::string value(static_cast<std::size_t>(size), '\0');
        const ssize_t read = ::lgetxattr(path.c_str(), name.c_str(), value.data(), value.size());
        if (read < 0)
        {
            const int error = errno;
            if (error == EINTR || error == ERANGE)
                continue;
            if (error == ENODATA)
                return std::nullopt;
            attribute_error("read", path, name, error);
        }
        if (read > size)
            continue; // The value grew between the two calls.
        value.resize(static_cast<std::size_t>(read));
        return value;
    }
}

/// @brief Removes one attribute, ignoring an attribute that already vanished.
/// @param path Entry to modify.
/// @param name Attribute name.
/// @throws std::runtime_error If the attribute cannot be removed.
void remove_attribute(const std::filesystem::path &path, const std::string &name)
{
    if (::lremovexattr(path.c_str(), name.c_str()) == 0)
        return;
    const int error = errno;
    if (error == ENODATA)
        return;
    attribute_error("remove", path, name, error);
}

/// @brief Removes overlay bookkeeping attributes from a merged entry.
/// @param path Rootfs path.
/// @throws std::runtime_error If an attribute cannot be listed or removed.
void strip_overlay_attributes(const std::filesystem::path &path)
{
    const auto attributes = list_attributes(path);
    if (!attributes)
        return;
    for (const std::string &name : *attributes)
    {
        if (is_overlay_attribute(name))
            remove_attribute(path, name);
    }
}

/// @brief Temporarily grants owner access needed to synchronize attributes.
///
/// @details Linux requires write permission to change or remove a user
/// attribute, and read permission to retrieve its value. A deployed file can
/// already have its final mode (for example 0444), including during an
/// unchanged redeployment, and a rootless build's source can be unreadable
/// even to its owner (mode 0000), so the mode must be opened up for the whole
/// synchronization and restored afterwards. Only an entry owned by the caller
/// (or one inspected by root) is changed; other entries retain their mode and
/// the attribute syscalls report any permission failure themselves.
class TemporaryAttributeAccess
{
public:
    /// @brief Prepares temporary access to a regular file or directory.
    /// @param path Entry whose attributes will be synchronized.
    /// @param write True for the destination (read and write), false for the source (read).
    /// @throws None.
    TemporaryAttributeAccess(const std::filesystem::path &path, bool write)
        : path_(path)
    {
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0 ||
            (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) ||
            (::geteuid() != 0 && info.st_uid != ::geteuid()))
            return;

        original_mode_ = info.st_mode & 07777U;
        mode_t required = S_IRUSR;
        if (write)
            required = S_ISDIR(info.st_mode) ? S_IRWXU : (S_IRUSR | S_IWUSR);
        if ((info.st_mode & required) == required)
            return;
        // If chmod is not possible, leave the mode untouched and let the
        // attribute operations use the permissions they already have.
        changed_ = ::chmod(path.c_str(), original_mode_ | required) == 0;
    }

    TemporaryAttributeAccess(const TemporaryAttributeAccess &) = delete;
    TemporaryAttributeAccess &operator=(const TemporaryAttributeAccess &) = delete;
    TemporaryAttributeAccess(TemporaryAttributeAccess &&) = delete;
    TemporaryAttributeAccess &operator=(TemporaryAttributeAccess &&) = delete;

    /// @brief Restores the original mode, including special permission bits.
    /// @return Zero, or the errno from a failed restoration.
    /// @throws None.
    int restore() noexcept
    {
        if (!changed_)
            return 0;
        if (::chmod(path_.c_str(), original_mode_) == 0)
        {
            changed_ = false;
            return 0;
        }
        return errno;
    }

    /// @brief Makes a best-effort restoration during stack unwinding.
    /// @throws None.
    ~TemporaryAttributeAccess() noexcept { (void)restore(); }

private:
    std::filesystem::path path_;
    mode_t original_mode_ = 0;
    bool changed_ = false;
};

/// @brief Synchronizes attributes without managing destination permissions.
/// @param source Upper-layer path; its non-overlay attributes are authoritative.
/// @param destination Rootfs path.
/// @throws std::runtime_error If the attribute sets cannot be read or synchronized.
void copy_attributes_impl(const std::filesystem::path &source,
                          const std::filesystem::path &destination)
{
    // A destination without extended attributes (a FAT ESP, for one) cannot
    // keep a stale one, and a source without them has none to keep.
    const auto destination_attributes = list_attributes(destination);
    if (!destination_attributes)
        return;
    const auto source_attributes = list_attributes(source).value_or(std::vector<std::string>{});

    // Only attributes successfully read from the source are retained. If one
    // disappeared after listing, its destination copy is obsolete as well.
    std::set<std::string> source_names;
    for (const std::string &name : source_attributes)
    {
        if (is_overlay_attribute(name))
            continue;
        const auto value = read_attribute(source, name);
        if (!value)
            continue;
        source_names.insert(name);
        const auto current = read_attribute(destination, name);
        if (current && *current == *value)
            continue;
        if (::lsetxattr(destination.c_str(), name.c_str(), value->data(), value->size(), 0) != 0)
        {
            const int error = errno;
            if (!skippable_set_error(name, error))
                attribute_error("set", destination, name, error);
        }
    }

    // The source is authoritative: a destination-only non-overlay attribute
    // (including a capability or ACL) must not survive a redeployment.
    // Overlay bookkeeping is excluded and is stripped by the overlay merger.
    for (const std::string &name : *destination_attributes)
    {
        if (!is_overlay_attribute(name) && !source_names.contains(name))
            remove_attribute(destination, name);
    }
}

/// @brief Synchronizes the non-overlay extended attributes of one entry.
/// @param source Upper-layer path; its non-overlay attributes are authoritative.
/// @param destination Rootfs path.
/// @throws std::runtime_error If the attribute sets cannot be read or synchronized.
void copy_attributes(const std::filesystem::path &source, const std::filesystem::path &destination)
{
    TemporaryAttributeAccess source_access(source, false);
    TemporaryAttributeAccess access(destination, true);
    try
    {
        copy_attributes_impl(source, destination);
    }
    catch (...)
    {
        const std::exception_ptr pending = std::current_exception();
        (void)source_access.restore();
        const int restore_error = access.restore();
        if (restore_error != 0)
            std::throw_with_nested(std::runtime_error("Unable to restore the mode of " +
                                                      destination.string() + ": " +
                                                      core::errno_text(restore_error)));
        std::rethrow_exception(pending);
    }
    if (const int restore_error = source_access.restore(); restore_error != 0)
        throw std::runtime_error("Unable to restore the mode of " + source.string() + ": " +
                                 core::errno_text(restore_error));
    if (const int restore_error = access.restore(); restore_error != 0)
        throw std::runtime_error("Unable to restore the mode of " + destination.string() + ": " +
                                 core::errno_text(restore_error));
}

} // namespace

namespace detail
{
void make_directory_accessible(const std::filesystem::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
        (info.st_mode & S_IRWXU) != S_IRWXU)
        (void)::chmod(path.c_str(), (info.st_mode & 07777) | S_IRWXU);
}

} // namespace detail

namespace
{
/// @brief Applies mode, owner, attributes, and times of @p info to a rootfs entry.
/// @param path Rootfs path.
/// @param info lstat() result of the upper entry.
/// @param attributes_from Upper-layer entry whose attributes are synchronized, if any.
/// @throws std::runtime_error If extended attributes cannot be synchronized.
/// @details Ownership changes the caller may not make are skipped.
void apply_metadata(const std::filesystem::path &path, const struct stat &info,
                    const std::filesystem::path *attributes_from = nullptr)
{
    if (::lchown(path.c_str(), info.st_uid, info.st_gid) != 0)
    {
        // Rootless merges cannot hand files to other users; the
        // ownership map records the intended owner instead.
    }
    // After lchown(), which drops security.capability. The copier temporarily
    // opens a read-only destination; chmod() below restores the final mode.
    if (attributes_from != nullptr)
        copy_attributes(*attributes_from, path);
    if (!S_ISLNK(info.st_mode))
        (void)::chmod(path.c_str(), info.st_mode & 07777);
    const std::array<timespec, 2> times{info.st_atim, info.st_mtim};
    (void)::utimensat(AT_FDCWD, path.c_str(), times.data(), AT_SYMLINK_NOFOLLOW);
}

/// @brief Throws the error of a failed copy into the rootfs.
/// @param destination Rootfs path being written.
/// @param what What failed, such as "copy" or "create the FIFO".
/// @param error errno value; 0 takes the current errno.
/// @throws std::runtime_error Always.
[[noreturn]] void fail_copy(const std::filesystem::path &destination, const std::string &what,
                            int error = 0)
{
    if (error == 0)
        error = errno;
    throw std::runtime_error("Unable to " + what + " " + destination.string() + ": " +
                             core::errno_text(error));
}

/// @brief Copies the contents of a regular upper-layer file into the pending rootfs file.
///
/// @details A source without owner-read permission gets it first. Interrupted
/// reads and writes are retried, and the copy's error wins over close()'s.
///
/// @param source Upper-layer file.
/// @param info lstat() result of @p source.
/// @param destination Rootfs path, for messages.
/// @param temporary Pending file that receives the contents; it is closed.
/// @throws std::runtime_error If the file cannot be read, written, or closed.
void copy_regular_contents(const std::filesystem::path &source, const struct stat &info,
                           const std::filesystem::path &destination, PendingFile &temporary)
{
    if ((info.st_mode & S_IRUSR) == 0)
        (void)::chmod(source.c_str(), (info.st_mode & 07777) | S_IRUSR);
    const core::FileDescriptor input(::open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!input)
        fail_copy(destination, "read the captured copy of");
    std::array<char, 1 << 16> buffer{};
    int copy_error = 0;
    for (;;)
    {
        const ssize_t count = ::read(input.get(), buffer.data(), buffer.size());
        if (count == 0)
            break;
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            copy_error = errno;
            break;
        }
        for (ssize_t written = 0; written < count;)
        {
            const ssize_t step = ::write(temporary.descriptor(), buffer.data() + written,
                                         static_cast<std::size_t>(count - written));
            if (step < 0 && errno == EINTR)
                continue;
            if (step <= 0)
            {
                copy_error = step < 0 ? errno : EIO;
                break;
            }
            written += step;
        }
        if (copy_error != 0)
            break;
    }
    // The copy's errno (ENOSPC, EIO) is the one to report, not close()'s.
    if (const int close_error = temporary.close(); copy_error == 0)
        copy_error = close_error;
    if (copy_error != 0)
        fail_copy(destination, "copy", copy_error);
}

/// @brief Creates a symbolic link, FIFO, or device node like an upper-layer entry under the
///        pending rootfs file's name.
/// @param source Upper-layer entry.
/// @param info lstat() result of @p source.
/// @param destination Rootfs path, for messages.
/// @param temporary Pending file whose name receives the entry.
/// @throws std::runtime_error If the entry cannot be read or created.
void create_special_entry(const std::filesystem::path &source, const struct stat &info,
                          const std::filesystem::path &destination, PendingFile &temporary)
{
    if (S_ISLNK(info.st_mode))
    {
        std::error_code error;
        const std::filesystem::path target = std::filesystem::read_symlink(source, error);
        if (error)
            fail_copy(destination, "copy the symlink", error.value());
        temporary.release_path();
        if (::symlink(target.c_str(), temporary.path().c_str()) != 0)
            fail_copy(destination, "copy the symlink");
        temporary.adopt_path();
    }
    else if (S_ISFIFO(info.st_mode))
    {
        temporary.release_path();
        if (::mkfifo(temporary.path().c_str(), info.st_mode & 07777) != 0)
            fail_copy(destination, "create the FIFO");
        temporary.adopt_path();
    }
    else
    {
        temporary.release_path();
        if (::mknod(temporary.path().c_str(), info.st_mode, info.st_rdev) != 0)
            fail_copy(destination, "create the device node");
        temporary.adopt_path();
    }
}

/// @brief Copies one non-directory entry to another filesystem.
/// @param source Upper-layer path.
/// @param info lstat() result of @p source.
/// @param destination Rootfs path (replaced atomically).
/// @param hard_links Already copied inodes (dev, ino) -> rootfs path.
/// @throws std::runtime_error If the copy fails.
void copy_across_filesystems(const std::filesystem::path &source, const struct stat &info,
                             const std::filesystem::path &destination,
                             std::map<std::pair<dev_t, ino_t>, std::filesystem::path> &hard_links)
{
    PendingFile temporary(destination, ".alfs-merge-");

    if (info.st_nlink > 1)
    {
        const auto linked = hard_links.find({info.st_dev, info.st_ino});
        if (linked != hard_links.end())
        {
            temporary.release_path();
            if (::link(linked->second.c_str(), temporary.path().c_str()) != 0)
                fail_copy(destination, "hard-link");
            temporary.adopt_path();
            temporary.commit();
            return;
        }
    }

    if (S_ISREG(info.st_mode))
    {
        copy_regular_contents(source, info, destination, temporary);
    }
    else
    {
        create_special_entry(source, info, destination, temporary);
    }
    // Owner and mode first: chown clears set-user-ID bits and
    // security.capability, so attributes and the restored mode come after it.
    apply_metadata(temporary.path(), info, &source);
    temporary.commit();
    if (info.st_nlink > 1)
        hard_links.emplace(std::make_pair(info.st_dev, info.st_ino), destination);
}

/// @brief Merges one upper layer into its rootfs directory.
class LayerMerger
{
public:
    /// @brief Prepares the merge of one layer.
    /// @param journal Journal that receives every merged path before it is moved.
    /// @param skipped In-root paths this layer never merges or deletes.
    /// @throws None.
    LayerMerger(MergeJournal &journal, std::vector<std::string> skipped)
        : journal_(journal)
        , skipped_(std::move(skipped))
    {
    }

    /// @brief Merges @p upper into @p lower, recursively.
    /// @param upper Upper directory.
    /// @param lower Matching rootfs directory.
    /// @param in_root In-root path of both.
    /// @throws std::runtime_error If an entry cannot be merged.
    void merge_directory(const std::filesystem::path &upper, const std::filesystem::path &lower,
                         const std::string &in_root)
    {
        make_directory_accessible(upper);
        make_directory_accessible(lower);
        std::vector<std::string> names;
        std::error_code error;
        for (const auto &entry : std::filesystem::directory_iterator(upper, error))
            names.push_back(entry.path().filename().string());
        if (error)
            throw std::runtime_error("Unable to read captured directory " + upper.string() + ": " +
                                     error.message());
        std::ranges::sort(names);

        for (const std::string &name : names)
        {
            const std::filesystem::path up = upper / name;
            const std::filesystem::path low = lower / name;
            const std::string path =
                std::format("{}/{}", in_root == "/" ? std::string_view{} : in_root, name);
            if (is_skipped(path))
                continue;

            struct stat up_info{};
            if (::lstat(up.c_str(), &up_info) != 0)
                continue;
            struct stat low_info{};
            const bool low_exists = ::lstat(low.c_str(), &low_info) == 0;

            if (is_whiteout(up, up_info))
            {
                // Never through a skipped path: /var/lib/alfs below a
                // deleted /var survives.
                if (low_exists)
                    remove_hidden(low, path);
                (void)::unlink(up.c_str());
                continue;
            }

            if (S_ISDIR(up_info.st_mode))
            {
                const bool preexisting = low_exists && S_ISDIR(low_info.st_mode);
                record(path, preexisting);
                if (low_exists && !S_ISDIR(low_info.st_mode))
                    remove_tree_forcibly(low);
                if (!preexisting && ::mkdir(low.c_str(), 0700) != 0 && errno != EEXIST)
                    throw std::runtime_error("Unable to create " + low.string() + ": " +
                                             core::errno_text(errno));
                if (preexisting && is_opaque_directory(up))
                    drop_hidden_children(up, low, path);
                merge_directory(up, low, path);
                apply_metadata(low, up_info, &up);
                (void)::rmdir(up.c_str());
                continue;
            }

            const bool preexisting =
                low_exists && ((S_ISREG(low_info.st_mode) && S_ISREG(up_info.st_mode)) ||
                               (S_ISLNK(low_info.st_mode) && S_ISLNK(up_info.st_mode)));
            record(path, preexisting);
            if (low_exists && S_ISDIR(low_info.st_mode))
            {
                if (contains_skipped(path))
                    throw std::runtime_error("Refusing to replace the directory " + path +
                                             " with a file: it holds alfs-next state or a "
                                             "mount point");
                remove_tree_forcibly(low);
            }
            if (::rename(up.c_str(), low.c_str()) == 0)
            {
                if (!S_ISLNK(up_info.st_mode))
                    strip_overlay_attributes(low);
                continue;
            }
            if (errno != EXDEV)
                throw std::runtime_error("Unable to install " + low.string() + ": " +
                                         core::errno_text(errno));
            copy_across_filesystems(up, up_info, low, hard_links_);
            (void)::unlink(up.c_str());
        }
    }

    [[nodiscard]] std::size_t removed() const { return removed_; }

private:
    /// @brief Journals a path before it is merged.
    /// @details A file name that is not UTF-8 is journaled exactly (core::set_json_bytes), so
    /// the manifest built from the journal still finds the file.
    /// @param path In-root path.
    /// @param preexisting Whether the path existed in the rootfs before the merge.
    /// @throws std::runtime_error If the journal cannot be written.
    void record(const std::string &path, bool preexisting)
    {
        nlohmann::json entry = nlohmann::json::object();
        core::set_json_bytes(entry, "p", path);
        entry["e"] = preexisting;
        journal_.append(entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }

    /// @brief Tells whether an in-root path is never merged (or deleted) by this layer.
    [[nodiscard]] bool is_skipped(const std::string &path) const
    {
        return std::ranges::any_of(skipped_, [&](const std::string &skip)
                                   { return same_or_below(path, skip); });
    }

    /// @brief Tells whether a skipped path lies strictly below an in-root path.
    [[nodiscard]] bool contains_skipped(const std::string &path) const
    {
        return std::ranges::any_of(skipped_, [&](const std::string &skip)
                                   { return skip != path && same_or_below(skip, path); });
    }

    /// @brief Removes a hidden rootfs entry, keeping skipped paths below it.
    /// @param host_path Rootfs path.
    /// @param in_root Its in-root path.
    /// @throws std::runtime_error If it cannot be read or removed.
    void remove_hidden(const std::filesystem::path &host_path, const std::string &in_root)
    {
        if (is_skipped(in_root))
            return;
        struct stat info{};
        if (contains_skipped(in_root) && ::lstat(host_path.c_str(), &info) == 0 &&
            S_ISDIR(info.st_mode))
        {
            // /var/lib is hidden but /var/lib/alfs is not: clear around it.
            std::error_code error;
            std::vector<std::string> names;
            for (const auto &entry : std::filesystem::directory_iterator(host_path, error))
                names.push_back(entry.path().filename().string());
            if (error)
                throw std::runtime_error("Unable to read " + host_path.string() + ": " +
                                         error.message());
            for (const std::string &name : names)
                remove_hidden(host_path / name, std::format("{}/{}", in_root, name));
            return;
        }
        remove_tree_forcibly(host_path);
        ++removed_;
    }

    /// @brief Deletes rootfs children an opaque upper directory hides.
    ///
    /// @details Skipped paths (alfs-next state, mount points, other layers'
    /// submounts) and the directories leading to them are kept even when the
    /// opaque directory hides them.
    void drop_hidden_children(const std::filesystem::path &upper,
                              const std::filesystem::path &lower, const std::string &in_root)
    {
        std::error_code error;
        std::vector<std::string> hidden;
        for (const auto &entry : std::filesystem::directory_iterator(lower, error))
        {
            const std::string name = entry.path().filename().string();
            struct stat info{};
            if (::lstat((upper / name).c_str(), &info) != 0)
                hidden.push_back(name);
        }
        if (error)
            throw std::runtime_error("Unable to read " + lower.string() + ": " + error.message());
        for (const std::string &name : hidden)
            remove_hidden(
                lower / name,
                std::format("{}/{}", in_root == "/" ? std::string_view{} : in_root, name));
    }

    MergeJournal &journal_;
    std::vector<std::string> skipped_;
    std::map<std::pair<dev_t, ino_t>, std::filesystem::path> hard_links_;
    std::size_t removed_ = 0;
};

/// @brief Tells whether a layer of a staging directory captured writes, following no link.
///
/// @param base Open staging directory.
/// @param base_path Its host path, for messages.
/// @param index Layer number.
/// @return True when `layer-<index>/upper` is a directory; false when it, or the layer's
///     directory, is missing, or the upper entry is no directory.
/// @throws std::runtime_error If the layer's directory or its upper directory is a symbolic
///     link, the layer's directory is another file type, or either cannot be looked up.
bool holds_captured_writes(int base, const std::filesystem::path &base_path, std::size_t index)
{
    const std::string name = layer_directory_name(index);
    const core::FileDescriptor layer = core::open_directory_no_follow(
        base, base_path, name, {.create = false, .path_only = false});
    if (!layer)
        return false;
    const std::filesystem::path upper = base_path / name / kUpperDirectory;
    struct stat info{};
    if (::fstatat(layer.get(), kUpperDirectory, &info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        const int error = errno;
        if (error == ENOENT)
            return false;
        throw std::runtime_error("Unable to inspect " + upper.string() + ": " +
                                 core::errno_text(error));
    }
    if (S_ISLNK(info.st_mode))
        throw std::runtime_error(
            core::wrong_type_message(layer.get(), kUpperDirectory, upper, "a directory"));
    return S_ISDIR(info.st_mode);
}

/// @brief Merges the captured writes of every layer into its destination.
///
/// @details The staging side is checked without following a link (open_staging_directory()
/// opened @p base), and so is the way from the rootfs to each layer's destination. Below
/// them the merge walks by path but enters only directories lstat() found, and no build
/// step runs meanwhile, so no link leads it out of either tree.
///
/// @param base Open staging directory.
/// @param base_path Its host path.
/// @param rootfs Target rootfs.
/// @param layers The staging's mounts, in layer order.
/// @param submounts In-root mount points layered separately.
/// @param journal Journal that receives every merged path before it is moved.
/// @return Number of rootfs entries deleted.
/// @throws std::runtime_error If an entry cannot be merged, or a symbolic link is in place of
///     a layer's directory or upper directory, or on the way to a layer's destination.
std::size_t merge_layers(int base, const std::filesystem::path &base_path,
                         const std::filesystem::path &rootfs,
                         const std::vector<OverlayMount> &layers,
                         const std::vector<std::string> &submounts, MergeJournal &journal)
{
    std::size_t removed = 0;
    for (std::size_t index = 0; index < layers.size(); ++index)
    {
        const OverlayMount &layer = layers[index];
        if (!holds_captured_writes(base, base_path, index))
            continue;
        check_layer_destination(rootfs, layer.destination);
        // Never merge alfs-next state, the sandbox's own mount points
        // (pseudo filesystems, scratch space, the bound sources), or
        // what other layers own (their mount points belong to them).
        std::vector<std::string> skipped = {"/var/lib/alfs", "/proc", "/sys",    "/dev",
                                            "/run",          "/tmp",  "/sources"};
        // Every submount below this layer's destination has a layer of
        // its own: nested ones (/usr/local inside /usr) included.
        const std::string &destination = layer.destination;
        for (const std::string &submount : submounts)
        {
            if (submount != destination && same_or_below(submount, destination))
                skipped.push_back(submount);
        }
        LayerMerger merger(journal, std::move(skipped));
        merger.merge_directory(layer.upper, layer.lower, layer.destination);
        removed += merger.removed();
    }
    return removed;
}

} // namespace

std::vector<MergedEntry> OverlayStaging::merge()
{
    const core::FileDescriptor base = open_staging_directory(rootfs_, base_, true);
    // The marker says that a merge is under way until it is removed below.
    (void)open_staging_file(base.get(), kMergeMarker, O_WRONLY | O_CREAT | O_TRUNC,
                            base_ / kMergeMarker);
    removed_ = 0;
    {
        MergeJournal journal(base.get(), base_);
        removed_ = merge_layers(base.get(), base_, rootfs_, mounts(), submounts_, journal);
    }
    if (::unlinkat(base.get(), kMergeMarker, 0) != 0)
    {
        if (const int error = errno; error != ENOENT)
            throw std::runtime_error("Unable to remove the merge marker " +
                                     (base_ / kMergeMarker).string() + ": " +
                                     core::errno_text(error));
    }
    return read_merge_journal(base.get(), base_);
}

void copy_extended_attributes(const std::filesystem::path &source,
                              const std::filesystem::path &destination)
{
    copy_attributes(source, destination);
}

} // namespace alfs::runner
