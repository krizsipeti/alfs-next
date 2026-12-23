#include "alfs/runner/OverlayTracking.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PendingFile.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "OverlayTrackingDetail.hpp"

namespace alfs::runner
{
using namespace detail;

TrackingMethod parse_tracking_method(std::string_view text)
{
    if (text == "auto")
        return TrackingMethod::Auto;
    if (text == "overlay")
        return TrackingMethod::Overlay;
    if (text == "snapshot")
        return TrackingMethod::Snapshot;
    throw std::runtime_error("Unknown file tracking method '" + std::string(text) +
                             "'; expected auto, overlay, or snapshot.");
}

std::string_view tracking_method_name(TrackingMethod method)
{
    switch (method)
    {
    case TrackingMethod::Overlay:
        return "overlay";
    case TrackingMethod::Snapshot:
        return "snapshot";
    case TrackingMethod::Auto:
        break;
    }
    return "auto";
}

namespace
{
/// @brief Splits a staging directory into its names below the rootfs.
///
/// @param rootfs Target rootfs.
/// @param base Staging directory.
/// @return The names, outermost first (`var`, `lib`, `alfs`, `overlay`, `<id>`).
/// @throws std::runtime_error If @p base is not below @p rootfs.
std::vector<std::string> staging_names(const std::filesystem::path &rootfs,
                                       const std::filesystem::path &base)
{
    const std::filesystem::path relative =
        core::normal_path(base).lexically_relative(core::normal_path(rootfs));
    std::vector<std::string> names;
    for (const std::filesystem::path &part : relative)
    {
        const std::string text = part.string();
        if (text == "..")
        {
            names.clear();
            break;
        }
        if (!text.empty() && text != ".")
            names.push_back(text);
    }
    if (names.empty())
        throw std::runtime_error("The overlay staging directory " + base.string() +
                                 " is not inside the root filesystem " + rootfs.string() + ".");
    return names;
}

/// @brief Opens the first names of a path below the rootfs, one at a time, never following a
///        link at any of them.
///
/// @param rootfs Target rootfs; a link leading to it is followed (it is the caller's own path).
/// @param names Names below @p rootfs, outermost first.
/// @param count How many leading names to open; 0 opens @p rootfs itself.
/// @param create Whether missing directories are created, @p rootfs included.
/// @return The open directory, or an empty object when one on the way is missing and
///     @p create is false.
/// @throws std::runtime_error If a name is a symbolic link or not a directory, or a directory
///     cannot be created or opened.
core::FileDescriptor open_names(const std::filesystem::path &rootfs,
                                const std::vector<std::string> &names, std::size_t count,
                                bool create)
{
    int root = ::open(rootfs.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0 && errno == ENOENT)
    {
        if (!create)
            return {};
        std::filesystem::create_directories(rootfs);
        root = ::open(rootfs.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    if (root < 0)
    {
        const int error = errno;
        throw std::runtime_error("Unable to open the root filesystem " + rootfs.string() + ": " +
                                 core::errno_text(error));
    }
    core::FileDescriptor directory(root);
    std::filesystem::path path = rootfs;
    for (std::size_t index = 0; index < count && directory; ++index)
    {
        path /= names[index];
        directory = open_real_directory(directory.get(), names[index], path, create);
    }
    return directory;
}

/// @brief Creates a directory in an open parent unless it exists, refusing anything else in
///        its place.
///
/// @param parent Open directory.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for messages.
/// @throws std::runtime_error If the entry is a symbolic link or not a directory, or it cannot
///     be created or inspected.
void make_real_directory(int parent, const std::string &name, const std::filesystem::path &path)
{
    // mkdirat() never follows a link at the name: an existing entry of any type gives EEXIST.
    if (::mkdirat(parent, name.c_str(), 0777) == 0)
        return;
    if (const int error = errno; error != EEXIST)
        throw std::runtime_error("Unable to create " + path.string() + ": " +
                                 core::errno_text(error));
    struct stat info{};
    if (::fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        const int error = errno;
        throw std::runtime_error("Unable to inspect " + path.string() + ": " +
                                 core::errno_text(error));
    }
    if (!S_ISDIR(info.st_mode))
        throw std::runtime_error(wrong_type_message(parent, name, path, "a directory"));
}

/// @brief Lists the entries of an open directory.
///
/// @param directory Open directory; its read position moves to the end.
/// @param path Host path of the directory, for messages.
/// @return The entry names, without `.` and `..`.
/// @throws std::runtime_error If the directory cannot be read.
std::vector<std::string> entry_names(int directory, const std::filesystem::path &path)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
    const int duplicate = ::fcntl(directory, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0)
    {
        const int error = errno;
        throw std::runtime_error("Unable to read " + path.string() + ": " +
                                 core::errno_text(error));
    }
    const std::unique_ptr<DIR, int (*)(DIR *)> stream(::fdopendir(duplicate), &::closedir);
    if (!stream)
    {
        const int error = errno;
        (void)::close(duplicate);
        throw std::runtime_error("Unable to read " + path.string() + ": " +
                                 core::errno_text(error));
    }
    std::vector<std::string> names;
    for (;;)
    {
        errno = 0;
        // The stream is private, and on Linux (glibc, musl) readdir() keeps its result in the
        // stream's own buffer.
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        const dirent *entry = ::readdir(stream.get());
        if (entry == nullptr)
        {
            if (const int error = errno; error != 0)
                throw std::runtime_error("Unable to read " + path.string() + ": " +
                                         core::errno_text(error));
            return names;
        }
        const std::string_view name = entry->d_name;
        if (name != "." && name != "..")
            names.emplace_back(name);
    }
}

/// @brief Removes an entry of an open directory, and everything below a directory, never
///        following a symbolic link.
///
/// @details A link is removed itself. Directories without owner rwx, such as the mode 000
/// work directories the kernel creates in an overlay's work directory, are opened up first.
///
/// @param parent Open directory holding the entry.
/// @param name Entry name in @p parent.
/// @param path Host path of the entry, for messages.
/// @throws std::runtime_error If an entry cannot be inspected, opened, read, or removed.
void remove_entry_at(int parent, const std::string &name, const std::filesystem::path &path)
{
    struct stat info{};
    if (::fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
    {
        const int error = errno;
        if (error == ENOENT)
            return;
        throw std::runtime_error("Unable to inspect " + path.string() + ": " +
                                 core::errno_text(error));
    }
    const bool directory = S_ISDIR(info.st_mode);
    if (directory)
    {
        if ((info.st_mode & S_IRWXU) != S_IRWXU)
        {
            // A failure shows below, when the directory cannot be opened or emptied.
            [[maybe_unused]] const int opened_up = ::fchmodat(
                parent, name.c_str(), (info.st_mode & 07777) | S_IRWXU, AT_SYMLINK_NOFOLLOW);
        }
        const core::FileDescriptor opened(
            ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!opened)
        {
            const int error = errno;
            throw std::runtime_error("Unable to open " + path.string() + ": " +
                                     core::errno_text(error));
        }
        for (const std::string &child : entry_names(opened.get(), path))
            remove_entry_at(opened.get(), child, path / child);
    }
    if (::unlinkat(parent, name.c_str(), directory ? AT_REMOVEDIR : 0) != 0)
    {
        if (const int error = errno; error != ENOENT)
            throw std::runtime_error("Unable to remove " + path.string() + ": " +
                                     core::errno_text(error));
    }
}

/// @brief Reads an open file to its end.
/// @param descriptor Open file, positioned at its start.
/// @param path Host path of the file, for messages.
/// @return The contents.
/// @throws std::runtime_error If reading fails.
std::string read_whole_file(int descriptor, const std::filesystem::path &path)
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
            const int error = errno;
            if (error == EINTR)
                continue;
            throw std::runtime_error("Unable to read " + path.string() + ": " +
                                     core::errno_text(error));
        }
        text.append(buffer.data(), static_cast<std::size_t>(count));
    }
}

/// @brief Creates the missing directories of every layer, refusing a symbolic link in place of
///        one, and checks the way to each layer's mount point.
///
/// @param base Open staging directory.
/// @param base_path Its host path, for messages.
/// @param rootfs Target rootfs.
/// @param layers The staging's mounts, in layer order.
/// @throws std::runtime_error If a directory is a symbolic link or not a directory, or cannot be
///     created, or a symbolic link is on the way to a mount point.
void create_layers(int base, const std::filesystem::path &base_path,
                   const std::filesystem::path &rootfs, const std::vector<OverlayMount> &layers)
{
    for (std::size_t index = 0; index < layers.size(); ++index)
    {
        const std::string name = layer_directory_name(index);
        const core::FileDescriptor layer = open_real_directory(base, name, base_path / name, true);
        make_real_directory(layer.get(), kUpperDirectory, layers[index].upper);
        make_real_directory(layer.get(), kWorkDirectory, layers[index].work);
        check_layer_destination(rootfs, layers[index].destination);
    }
}
} // namespace

namespace detail
{
bool same_or_below(std::string_view path, std::string_view prefix)
{
    if (prefix == "/")
        return true;
    return path == prefix ||
           (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
}

std::string layer_directory_name(std::size_t index)
{
    return kLayerPrefix + std::to_string(index);
}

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

core::FileDescriptor open_real_directory(int parent, const std::string &name,
                                         const std::filesystem::path &path, bool create)
{
    // mkdirat() never follows a link at the name: an existing entry of any type gives EEXIST.
    if (create && ::mkdirat(parent, name.c_str(), 0777) != 0)
    {
        if (const int error = errno; error != EEXIST)
            throw std::runtime_error("Unable to create " + path.string() + ": " +
                                     core::errno_text(error));
    }
    const int descriptor =
        ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor >= 0)
        return core::FileDescriptor(descriptor);
    const int error = errno;
    if (error == ENOENT && !create)
        return {};
    if (error == ELOOP || error == ENOTDIR)
        throw std::runtime_error(wrong_type_message(parent, name, path, "a directory"));
    throw std::runtime_error("Unable to open " + path.string() + ": " + core::errno_text(error));
}

core::FileDescriptor open_staging_directory(const std::filesystem::path &rootfs,
                                            const std::filesystem::path &base, bool create)
{
    const std::vector<std::string> names = staging_names(rootfs, base);
    return open_names(rootfs, names, names.size(), create);
}

core::FileDescriptor open_staging_file(int directory, const std::string &name, int flags,
                                       const std::filesystem::path &path)
{
    // O_NONBLOCK: a FIFO in the file's place fails (ENXIO) instead of blocking the build;
    // a regular file ignores it.
    const int descriptor =
        ::openat(directory, name.c_str(), flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0666);
    if (descriptor < 0)
    {
        const int error = errno;
        if (error == ENOENT && (flags & O_CREAT) == 0)
            return {};
        if (error == ELOOP || error == EISDIR || error == ENXIO)
            throw std::runtime_error(wrong_type_message(directory, name, path, "a regular file"));
        throw std::runtime_error("Unable to open " + path.string() + ": " +
                                 core::errno_text(error));
    }
    core::FileDescriptor file(descriptor);
    struct stat info{};
    if (::fstat(file.get(), &info) != 0)
    {
        const int error = errno;
        throw std::runtime_error("Unable to inspect " + path.string() + ": " +
                                 core::errno_text(error));
    }
    if (!S_ISREG(info.st_mode))
        throw std::runtime_error(path.string() + " is not a regular file.");
    return file;
}

void check_layer_destination(const std::filesystem::path &rootfs, std::string_view destination)
{
    core::FileDescriptor directory(::open(rootfs.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!directory)
    {
        const int error = errno;
        throw std::runtime_error("Unable to open the root filesystem " + rootfs.string() + ": " +
                                 core::errno_text(error));
    }
    std::filesystem::path path = rootfs;
    for (const std::filesystem::path &part : std::filesystem::path(destination).relative_path())
    {
        const std::string name = part.string();
        if (name.empty() || name == ".")
            continue;
        if (name == "..")
            throw std::runtime_error("The overlay mount point " + std::string(destination) +
                                     " leaves the root filesystem.");
        path /= name;
        // O_PATH: only the type matters, and a mount point may be unreadable (an ESP).
        const int next =
            ::openat(directory.get(), name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0)
        {
            const int error = errno;
            if (error == ENOENT)
                return;
            if (error == ELOOP || error == ENOTDIR)
                throw std::runtime_error(
                    wrong_type_message(directory.get(), name, path, "a directory"));
            throw std::runtime_error("Unable to open " + path.string() + ": " +
                                     core::errno_text(error));
        }
        directory = core::FileDescriptor(next);
    }
}

MergeJournal::MergeJournal(int base, const std::filesystem::path &base_path)
    : path_(base_path / kMergeJournal)
    , file_(open_staging_file(base, kMergeJournal, O_WRONLY | O_CREAT | O_APPEND, path_))
{
}

void MergeJournal::append(std::string record)
{
    record.push_back('\n');
    std::string_view rest = record;
    while (!rest.empty())
    {
        const ssize_t written = ::write(file_.get(), rest.data(), rest.size());
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
        {
            const int error = written < 0 ? errno : EIO;
            throw std::runtime_error("Unable to write the overlay merge journal " + path_.string() +
                                     ": " + core::errno_text(error));
        }
        rest.remove_prefix(static_cast<std::size_t>(written));
    }
}

std::vector<MergedEntry> read_merge_journal(int base, const std::filesystem::path &base_path)
{
    const std::filesystem::path path = base_path / kMergeJournal;
    const core::FileDescriptor file = open_staging_file(base, kMergeJournal, O_RDONLY, path);
    std::vector<MergedEntry> entries;
    if (!file)
        return entries;
    std::istringstream journal(read_whole_file(file.get(), path));
    std::set<std::string> seen;
    for (std::string line; std::getline(journal, line);)
    {
        if (line.empty())
            continue;
        nlohmann::json record;
        try
        {
            record = nlohmann::json::parse(line);
        }
        catch (const nlohmann::json::exception &)
        {
            continue; // a torn last line of an interrupted merge
        }
        if (!record.is_object() || !record.contains("p") || !record["p"].is_string())
            continue;
        const std::string merged = core::json_bytes(record, "p");
        if (merged.empty() || !seen.insert(merged).second)
            continue;
        const auto existed = record.find("e");
        entries.push_back(
            {merged, existed != record.end() && existed->is_boolean() && existed->get<bool>()});
    }
    return entries;
}
} // namespace detail

namespace
{

/// @brief Decodes the octal escapes (\040 etc.) used in mountinfo paths.
/// @param text Escaped mount point.
/// @return Decoded path.
/// @throws None.
std::string unescape_mountinfo(std::string_view text)
{
    std::string result;
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if (text[index] == '\\' && index + 3 < text.size())
        {
            const std::string_view digits = text.substr(index + 1, 3);
            if (digits.size() == 3 &&
                std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '7'; }))
            {
                result.push_back(static_cast<char>((digits[0] - '0') * 64 + (digits[1] - '0') * 8 +
                                                   (digits[2] - '0')));
                index += 3;
                continue;
            }
        }
        result.push_back(text[index]);
    }
    return result;
}

} // namespace

void remove_tree_forcibly(const std::filesystem::path &path)
{
    std::error_code error;
    if (!std::filesystem::exists(std::filesystem::symlink_status(path, error)))
        return;
    std::filesystem::remove_all(path, error);
    if (!error)
        return;
    // Overlay work directories are created mode 000; open them up first.
    std::vector<std::filesystem::path> pending = {path};
    while (!pending.empty())
    {
        const std::filesystem::path current = pending.back();
        pending.pop_back();
        struct stat info{};
        if (::lstat(current.c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
            continue;
        make_directory_accessible(current);
        std::error_code walk_error;
        for (const auto &entry : std::filesystem::directory_iterator(current, walk_error))
            pending.push_back(entry.path());
    }
    error.clear();
    std::filesystem::remove_all(path, error);
    if (error)
        throw std::runtime_error("Unable to remove " + path.string() + ": " + error.message());
}

std::vector<std::string> overlay_submount_points(const std::filesystem::path &rootfs,
                                                 const std::filesystem::path &sources,
                                                 std::string_view mountinfo)
{
    static constexpr std::array<std::string_view, 12> kLayeredTrees = {
        "/usr", "/opt",  "/etc", "/var",   "/boot",  "/srv",
        "/bin", "/sbin", "/lib", "/lib32", "/lib64", "/libx32"};
    const std::string root = core::normal_path(rootfs).string();
    const std::string sources_path =
        sources.empty() ? std::string() : core::normal_path(sources).string();
    std::set<std::string> points;
    std::size_t line_start = 0;
    while (line_start < mountinfo.size())
    {
        std::size_t line_end = mountinfo.find('\n', line_start);
        if (line_end == std::string_view::npos)
            line_end = mountinfo.size();
        const std::string_view line = mountinfo.substr(line_start, line_end - line_start);
        line_start = line_end + 1;

        // Fields: id parent major:minor root mount-point ...
        std::size_t field_start = 0;
        std::string_view mount_point;
        for (int field = 0; field < 5; ++field)
        {
            const std::size_t field_end = line.find(' ', field_start);
            const std::string_view value = line.substr(
                field_start, field_end == std::string_view::npos ? std::string_view::npos
                                                                 : field_end - field_start);
            if (field == 4)
                mount_point = value;
            if (field_end == std::string_view::npos)
                break;
            field_start = field_end + 1;
        }
        if (mount_point.empty())
            continue;
        const std::string host_path = unescape_mountinfo(mount_point);
        if (!sources_path.empty() && same_or_below(host_path, sources_path))
            continue;
        std::string in_root;
        if (root == "/")
            in_root = host_path;
        else if (host_path.size() > root.size() && host_path.starts_with(root) &&
                 host_path[root.size()] == '/')
            in_root = host_path.substr(root.size());
        else
            continue;
        if (in_root == "/" || same_or_below(in_root, "/var/tmp") ||
            same_or_below(in_root, "/var/lib/alfs"))
            continue;
        if (std::ranges::none_of(kLayeredTrees, [&](std::string_view tree)
                                 { return same_or_below(in_root, tree); }))
            continue;
        points.insert(in_root);
    }
    std::vector<std::string> ordered(points.begin(), points.end());
    // Parents before children: sort by depth, then name.
    std::ranges::stable_sort(ordered,
                             [](const std::string &left, const std::string &right)
                             {
                                 return std::count(left.begin(), left.end(), '/') <
                                        std::count(right.begin(), right.end(), '/');
                             });
    return ordered;
}

std::filesystem::path overlay_staging_directory(const std::filesystem::path &rootfs,
                                                std::string_view node_id)
{
    return rootfs / "var" / "lib" / "alfs" / "overlay" /
           package_manifest_path(rootfs, node_id).stem();
}

OverlayStaging::OverlayStaging(std::filesystem::path base, std::filesystem::path rootfs,
                               std::vector<std::string> submounts)
    : base_(std::move(base))
    , rootfs_(std::move(rootfs))
    , submounts_(std::move(submounts))
{
}

std::vector<OverlayMount> OverlayStaging::mounts() const
{
    std::vector<OverlayMount> result;
    const std::filesystem::path root_layer = base_ / layer_directory_name(0);
    result.push_back({rootfs_, root_layer / kUpperDirectory, root_layer / kWorkDirectory, "/"});
    for (std::size_t index = 0; index < submounts_.size(); ++index)
    {
        const std::filesystem::path layer = base_ / layer_directory_name(index + 1);
        result.push_back({rootfs_ / submounts_[index].substr(1), layer / kUpperDirectory,
                          layer / kWorkDirectory, submounts_[index]});
    }
    return result;
}

bool OverlayStaging::has_layers() const
{
    try
    {
        const core::FileDescriptor base = open_staging_directory(rootfs_, base_, false);
        if (!base)
            return false;
        for (std::size_t index = 0; index <= submounts_.size(); ++index)
        {
            const std::string name = layer_directory_name(index);
            const core::FileDescriptor layer =
                open_real_directory(base.get(), name, base_ / name, false);
            struct stat info{};
            if (!layer ||
                ::fstatat(layer.get(), kUpperDirectory, &info, AT_SYMLINK_NOFOLLOW) != 0 ||
                !S_ISDIR(info.st_mode))
                return false;
        }
        return true;
    }
    catch (const std::exception &)
    {
        // A link or another file type on the way: no layers of this package are there.
        return false;
    }
}

bool OverlayStaging::merge_pending() const
{
    try
    {
        const core::FileDescriptor base = open_staging_directory(rootfs_, base_, false);
        // A marker of any type counts; merge() refuses one that is not a regular file.
        struct stat info{};
        return base && ::fstatat(base.get(), kMergeMarker, &info, AT_SYMLINK_NOFOLLOW) == 0;
    }
    catch (const std::exception &)
    {
        // A link or another file type on the way: no merge of this package is there.
        return false;
    }
}

void OverlayStaging::reset_layers()
{
    const core::FileDescriptor base = open_staging_directory(rootfs_, base_, true);
    for (const std::string &name : entry_names(base.get(), base_))
    {
        if (name.starts_with(kLayerPrefix))
            remove_entry_at(base.get(), name, base_ / name);
    }
    create_layers(base.get(), base_, rootfs_, mounts());
}

void OverlayStaging::ensure_layers() const
{
    const core::FileDescriptor base = open_staging_directory(rootfs_, base_, true);
    create_layers(base.get(), base_, rootfs_, mounts());
}

void OverlayStaging::discard()
{
    const std::vector<std::string> names = staging_names(rootfs_, base_);
    const core::FileDescriptor parent = open_names(rootfs_, names, names.size() - 1, false);
    if (!parent)
        return; // A directory on the way is missing, so nothing is staged.
    // A link in the staging directory's own place is removed itself, never followed.
    remove_entry_at(parent.get(), names.back(), base_);
}

} // namespace alfs::runner
