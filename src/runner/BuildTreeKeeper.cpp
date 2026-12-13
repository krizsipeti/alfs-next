#include "alfs/runner/BuildTreeKeeper.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <system_error>

namespace alfs::runner
{
namespace
{
/// @brief Compares two strings, ignoring ASCII case.
/// @param left First string.
/// @param right Second string.
/// @return True when both are equal apart from case.
/// @throws None.
bool equals_ignoring_case(std::string_view left, std::string_view right)
{
    return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                      [](unsigned char a, unsigned char b)
                      { return std::tolower(a) == std::tolower(b); });
}

/// @brief Moves a directory, copying it when source and destination are on different filesystems.
/// @param from Directory to move.
/// @param to New path; must not exist.
/// @throws std::runtime_error If the move or the copy fails.
void move_directory(const std::filesystem::path &from, const std::filesystem::path &to)
{
    std::error_code rename_error;
    std::filesystem::rename(from, to, rename_error);
    if (!rename_error)
    {
        return;
    }
    if (rename_error != std::errc::cross_device_link)
    {
        throw std::runtime_error("Unable to move build tree " + from.string() + " to " +
                                 to.string() + ": " + rename_error.message());
    }
    std::error_code copy_error;
    std::filesystem::copy(from, to,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::copy_symlinks,
                          copy_error);
    if (!copy_error)
    {
        std::filesystem::remove_all(from, copy_error);
    }
    if (copy_error)
    {
        throw std::runtime_error("Unable to copy build tree " + from.string() + " to " +
                                 to.string() + ": " + copy_error.message());
    }
}

/// @brief Lists the kernel module directories of a target, each one once.
/// @param rootfs_dir Target root filesystem.
/// @return `<rootfs>/usr/lib/modules`, plus `<rootfs>/lib/modules` when /lib is a real directory.
/// @throws None.
std::vector<std::filesystem::path> module_directories(const std::filesystem::path &rootfs_dir)
{
    std::vector<std::filesystem::path> directories{rootfs_dir / "usr" / "lib" / "modules"};
    std::error_code status_error;
    // A /lib -> usr/lib link is already covered, and following it could leave the rootfs.
    if (std::filesystem::symlink_status(rootfs_dir / "lib", status_error).type() ==
        std::filesystem::file_type::directory)
    {
        directories.push_back(rootfs_dir / "lib" / "modules");
    }
    return directories;
}

/// @brief Repoints one link when it targets an old tree path.
/// @param link Link on the host.
/// @param old_paths Old tree paths the link may point into.
/// @param new_path Tree path inside the target.
/// @return The new target, or an empty string when the link was left alone.
/// @throws std::runtime_error If the link cannot be replaced.
std::string relink(const std::filesystem::path &link, const std::vector<std::string> &old_paths,
                   const std::string &new_path)
{
    std::error_code error;
    const std::string target = std::filesystem::read_symlink(link, error).string();
    if (error)
    {
        return {};
    }
    for (const std::string &old_path : old_paths)
    {
        if (target != old_path && !target.starts_with(old_path + "/"))
        {
            continue;
        }
        const std::string new_target = new_path + target.substr(old_path.size());
        std::filesystem::remove(link, error);
        if (!error)
        {
            std::filesystem::create_symlink(new_target, link, error);
        }
        if (error)
        {
            throw std::runtime_error("Unable to repoint " + link.string() + " to " + new_target +
                                     ": " + error.message());
        }
        return new_target;
    }
    return {};
}
} // namespace

/// @brief Tells whether a `keep_build_trees` entry names a package.
/// @param entry Node ID, page ID, or package name with or without its version.
/// @param node Package node.
/// @return True when the entry names the node, ignoring case.
/// @throws None.
bool keep_entry_matches(std::string_view entry, const core::PackageNode &node)
{
    const std::string_view node_id = node.node_id;
    const std::size_t colon = node_id.find(':');
    const std::string_view page_id =
        colon == std::string_view::npos ? node_id : node_id.substr(colon + 1);
    const std::string_view name = node.name;
    // "Linux-7.3.6" -> "Linux". Names with more after the version, such as
    // "Linux-7.3.6 API Headers", keep their full name only.
    std::string_view base_name = name;
    for (std::size_t dash = name.find('-'); dash != std::string_view::npos;
         dash = name.find('-', dash + 1))
    {
        if (dash + 1 < name.size() && std::isdigit(static_cast<unsigned char>(name[dash + 1])))
        {
            if (name.find(' ', dash) == std::string_view::npos)
            {
                base_name = name.substr(0, dash);
            }
            break;
        }
    }
    return equals_ignoring_case(entry, node_id) || equals_ignoring_case(entry, page_id) ||
           equals_ignoring_case(entry, name) || equals_ignoring_case(entry, base_name);
}

/// @brief Moves a successfully built source tree to `/usr/src` and repoints kernel module links.
/// @param rootfs_dir Target root filesystem on the host.
/// @param sources_dir Sources directory on the host.
/// @param tree Extracted source tree.
/// @return Where the tree went and which links were rewritten.
/// @throws std::runtime_error If the tree cannot be moved or a link rewritten.
KeptBuildTree keep_build_tree(const std::filesystem::path &rootfs_dir,
                              const std::filesystem::path &sources_dir,
                              const std::filesystem::path &tree)
{
    const std::string name = tree.filename().string();
    if (name.empty() || name == "." || name == "..")
    {
        throw std::runtime_error("Cannot keep build tree " + tree.string() +
                                 ": no directory name.");
    }
    KeptBuildTree kept;
    kept.target_path = "/usr/src/" + name;
    kept.host_path = rootfs_dir / "usr" / "src" / name;

    std::error_code error;
    std::filesystem::create_directories(kept.host_path.parent_path(), error);
    if (error)
    {
        throw std::runtime_error("Unable to create " + kept.host_path.parent_path().string() +
                                 ": " + error.message());
    }
    // Replace the tree an earlier build of the package kept.
    std::filesystem::remove_all(kept.host_path, error);
    if (error)
    {
        throw std::runtime_error("Unable to replace kept build tree " + kept.host_path.string() +
                                 ": " + error.message());
    }
    move_directory(tree, kept.host_path);

    const std::vector<std::string> old_paths = {"/sources/" + name,
                                                (sources_dir / name).lexically_normal().string()};
    for (const std::filesystem::path &modules : module_directories(rootfs_dir))
    {
        std::filesystem::directory_iterator version(modules, error);
        if (error)
        {
            error.clear();
            continue;
        }
        for (; version != std::filesystem::directory_iterator(); version.increment(error))
        {
            for (const char *link_name : {"build", "source"})
            {
                const std::filesystem::path link = version->path() / link_name;
                if (!std::filesystem::is_symlink(std::filesystem::symlink_status(link, error)))
                {
                    continue;
                }
                std::string new_target = relink(link, old_paths, kept.target_path);
                if (!new_target.empty())
                {
                    kept.relinked.push_back(
                        {"/" + link.lexically_relative(rootfs_dir).generic_string(),
                         std::move(new_target)});
                }
            }
        }
    }
    return kept;
}
} // namespace alfs::runner
