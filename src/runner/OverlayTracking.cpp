#include "alfs/runner/OverlayTracking.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PendingFile.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <sys/stat.h>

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

namespace detail
{
bool same_or_below(std::string_view path, std::string_view prefix)
{
    if (prefix == "/")
        return true;
    return path == prefix ||
           (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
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
    result.push_back({rootfs_, base_ / "layer-0" / "upper", base_ / "layer-0" / "work", "/"});
    for (std::size_t index = 0; index < submounts_.size(); ++index)
    {
        const std::filesystem::path layer = base_ / ("layer-" + std::to_string(index + 1));
        result.push_back({rootfs_ / submounts_[index].substr(1), layer / "upper", layer / "work",
                          submounts_[index]});
    }
    return result;
}

bool OverlayStaging::has_layers() const
{
    std::error_code error;
    for (const OverlayMount &mount : mounts())
    {
        if (!std::filesystem::is_directory(mount.upper, error))
            return false;
    }
    return true;
}

bool OverlayStaging::merge_pending() const
{
    std::error_code error;
    return std::filesystem::exists(base_ / "merging", error);
}

void OverlayStaging::reset_layers()
{
    std::error_code error;
    if (std::filesystem::is_directory(base_, error))
    {
        for (const auto &entry : std::filesystem::directory_iterator(base_, error))
        {
            if (entry.path().filename().string().starts_with("layer-"))
                remove_tree_forcibly(entry.path());
        }
    }
    ensure_layers();
}

void OverlayStaging::ensure_layers() const
{
    for (const OverlayMount &mount : mounts())
    {
        std::filesystem::create_directories(mount.upper);
        std::filesystem::create_directories(mount.work);
    }
}

void OverlayStaging::discard()
{
    remove_tree_forcibly(base_);
}

} // namespace alfs::runner
