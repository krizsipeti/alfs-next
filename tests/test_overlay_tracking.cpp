#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
using alfs::test::require;

/// @brief Writes a text file, creating parent directories.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::trunc);
    if (!output)
        throw std::runtime_error("cannot write " + path.string());
    output << text;
}

/// @brief Reads a text file.
/// @param path File to read.
/// @return Content.
/// @throws None.
std::string read_file(const fs::path &path)
{
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Creates an overlay whiteout the way the kernel or newer kernels do.
/// @param path Upper-layer path.
/// @return True when a whiteout could be created here.
/// @throws None.
bool make_whiteout(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    if (::mknod(path.c_str(), S_IFCHR | 0000, makedev(0, 0)) == 0)
        return true;
    write_file(path, "");
    if (::setxattr(path.c_str(), "user.overlay.whiteout", "y", 1, 0) == 0)
        return true;
    fs::remove(path);
    return false;
}

/// @brief Finds a merged entry.
/// @param entries Merge result.
/// @param path In-root path.
/// @return Entry or nullptr.
/// @throws None.
const MergedEntry *find(const std::vector<MergedEntry> &entries, const std::string &path)
{
    const auto it =
        std::ranges::find_if(entries, [&](const MergedEntry &entry) { return entry.path == path; });
    return it == entries.end() ? nullptr : &*it;
}

/// @brief Checks that a failed attribute write is reported.
/// @param root Scratch directory.
/// @throws None.
void check_attribute_sync_failure(const fs::path &root)
{
    const fs::path source = root / "attribute-source";
    const fs::path destination = root / "attribute-destination";
    write_file(source, "source");
    write_file(root / "attribute-target", "target");
    fs::create_symlink(root / "attribute-target", destination);
    const bool tagged = ::setxattr(source.c_str(), "user.alfs.failure", "value", 5, 0) == 0;
    if (!tagged)
    {
        alfs::test::skip_check("attribute failure check needs user xattrs");
        return;
    }

    // lsetxattr() refuses user attributes on a symbolic link, including for
    // root, so this exercises the error path without requiring privileges.
    bool failed = false;
    try
    {
        copy_extended_attributes(source, destination);
    }
    catch (const std::runtime_error &error)
    {
        failed = std::string(error.what()).find("user.alfs.failure") != std::string::npos;
    }
    require(failed, "an attribute write failure must be reported");
}

/// @brief Overlay layer layout, merging, journaling, and manifests.
void test_layers_and_merge()
{
    const fs::path root = alfs::test::make_temp_dir("alfs-next-overlay");
    const fs::path rootfs = root / "rootfs";

    // Methods and mount detection.
    require(parse_tracking_method("auto") == TrackingMethod::Auto &&
                parse_tracking_method("overlay") == TrackingMethod::Overlay &&
                parse_tracking_method("snapshot") == TrackingMethod::Snapshot,
            "tracking methods should parse");
    bool rejected = false;
    try
    {
        (void)parse_tracking_method("diff");
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    require(rejected, "unknown tracking methods are rejected");

    const std::string mountinfo = "22 1 8:2 / / rw - ext4 /dev/sda2 rw\n"
                                  "23 22 0:5 / /proc rw - proc proc rw\n"
                                  "30 22 8:3 / /mnt/lfs rw - ext4 /dev/sda3 rw\n"
                                  "31 30 8:4 / /mnt/lfs/boot rw - ext4 /dev/sda4 rw\n"
                                  "32 31 8:1 / /mnt/lfs/boot/efi rw - vfat /dev/sda1 rw\n"
                                  "33 30 8:5 / /mnt/lfs/home rw - ext4 /dev/sda5 rw\n"
                                  "34 30 0:40 / /mnt/lfs/var/tmp rw - tmpfs tmpfs rw\n"
                                  "35 30 8:6 / /mnt/lfs/sources rw - ext4 /dev/sda6 rw\n"
                                  "36 30 8:7 / /mnt/lfs/opt/my\\040apps rw - ext4 /dev/sda7 rw\n"
                                  "37 30 0:41 / /mnt/lfs/proc rw - proc proc rw\n";
    const std::vector<std::string> staged_points =
        overlay_submount_points("/mnt/lfs", "/mnt/lfs/sources", mountinfo);
    require((staged_points == std::vector<std::string>{"/boot", "/boot/efi", "/opt/my apps"}),
            "system submounts get layers, parents first; home, var/tmp, sources, "
            "and pseudo filesystems do not");
    require(overlay_submount_points("/mnt/lfs/", "/mnt/lfs/sources", mountinfo) == staged_points,
            "a rootfs path with a trailing slash finds the same submounts");
    const std::vector<std::string> live_points =
        overlay_submount_points("/", "/var/tmp/alfs-sources", mountinfo);
    require(std::ranges::find(live_points, "/proc") == live_points.end() &&
                std::ranges::find(live_points, "/mnt/lfs") == live_points.end(),
            "a live root layers neither /proc nor unrelated mounts");

    // Staging layout and sandbox arguments.
    const fs::path base = overlay_staging_directory(rootfs, "blfs:demo");
    require(base == rootfs / "var/lib/alfs/overlay/blfs-demo", "staging lives in the target");
    OverlayStaging staging(base, rootfs, {"/boot"});
    const std::vector<OverlayMount> mounts = staging.mounts();
    require(mounts.size() == 2 && mounts[0].destination == "/" && mounts[0].lower == rootfs &&
                mounts[1].destination == "/boot" && mounts[1].lower == rootfs / "boot",
            "one layer for the root and one per submount");
    {
        NamespaceJail jail(rootfs, {}, rootfs / "sources");
        require((jail.root_mount_arguments(rootfs) ==
                 std::vector<std::string>{"--bind", rootfs.string(), "/"}),
                "without overlays the rootfs is bound directly");
        jail.set_overlay_mounts(mounts);
        const std::vector<std::string> args = jail.root_mount_arguments(rootfs);
        require(args.size() == 12 && args[0] == "--overlay-src" && args[1] == rootfs.string() &&
                    args[2] == "--overlay" && args[5] == "/" && args[11] == "/boot",
                "overlay arguments mount the root first");
    }

    // Lower (rootfs) content.
    write_file(rootfs / "usr/bin/old-tool", "old");
    write_file(rootfs / "usr/share/doc/keep", "keep");
    write_file(rootfs / "usr/share/demo/stale", "stale");
    write_file(rootfs / "etc/demo.conf", "default");
    write_file(rootfs / "usr/lib/libgone.la", "la");
    write_file(rootfs / "boot/existing", "boot");
    fs::create_directories(rootfs / "usr/lib/replaced-by-file");

    staging.reset_layers();
    require(staging.has_layers() && !staging.merge_pending(), "fresh layers exist");
    const fs::path upper = mounts[0].upper;
    const fs::path boot_upper = mounts[1].upper;
    // What a package "wrote" through the overlay.
    write_file(upper / "usr/bin/demo", "demo-binary");
    write_file(upper / "usr/bin/old-tool", "new");
    ::chmod((upper / "usr/bin/demo").c_str(), 04755);
    fs::create_symlink("demo", upper / "usr/bin/demo-link");
    fs::create_hard_link(upper / "usr/bin/demo", upper / "usr/bin/demo-hard");
    write_file(upper / "etc/demo.conf", "configured");
    write_file(upper / "usr/lib/replaced-by-file", "file now");
    write_file(upper / "var/lib/alfs/should-not-merge", "x");
    write_file(boot_upper / "vmlinuz-demo", "kernel");
    fs::create_directories(upper / "usr/share/demo");
    write_file(upper / "usr/share/demo/new", "new");
    // A file name in another encoding (Latin-1) and a link to it.
    write_file(upper / "usr/bin/caf\xe9", "latin1");
    fs::create_symlink("caf\xe9", upper / "usr/bin/cafe-link");
    const bool whiteouts = make_whiteout(upper / "usr/lib/libgone.la");
    const bool opaque =
        ::setxattr((upper / "usr/share/demo").c_str(), "user.overlay.opaque", "y", 1, 0) == 0;
    if (!whiteouts || !opaque)
        alfs::test::skip_check("whiteout/opaque checks need user xattrs or mknod here");
    ::chmod((upper / "usr/share").c_str(), 0555); // read-only upper dirs still merge

    const std::vector<MergedEntry> merged = staging.merge();
    require(!staging.merge_pending(), "a finished merge clears its marker");
    require(read_file(rootfs / "usr/bin/demo") == "demo-binary" &&
                read_file(rootfs / "usr/bin/old-tool") == "new" &&
                read_file(rootfs / "etc/demo.conf") == "configured" &&
                read_file(rootfs / "boot/vmlinuz-demo") == "kernel" &&
                read_file(rootfs / "usr/share/doc/keep") == "keep" &&
                read_file(rootfs / "boot/existing") == "boot",
            "captured files replace or join the rootfs content");
    require(fs::is_regular_file(rootfs / "usr/lib/replaced-by-file"),
            "a file replaces a directory of the same name");
    require(fs::read_symlink(rootfs / "usr/bin/demo-link") == "demo", "symlinks are merged");
    require(fs::equivalent(rootfs / "usr/bin/demo", rootfs / "usr/bin/demo-hard"),
            "hard links stay hard links");
    struct stat demo_info{};
    require(::stat((rootfs / "usr/bin/demo").c_str(), &demo_info) == 0 &&
                (demo_info.st_mode & 07777) == 04755,
            "modes, including set-user-ID, survive the merge");
    require(!fs::exists(rootfs / "var/lib/alfs/should-not-merge"),
            "alfs-next state in the upper layer is ignored");
    if (whiteouts)
        require(!fs::exists(rootfs / "usr/lib/libgone.la") && staging.removed_count() >= 1,
                "whiteouts delete rootfs entries");
    if (opaque)
        require(!fs::exists(rootfs / "usr/share/demo/stale") &&
                    fs::exists(rootfs / "usr/share/demo/new"),
                "opaque directories drop hidden rootfs children");

    {
        // Directory metadata is merged in place, so an attribute present only
        // on the old lower directory must be removed as well as copied afresh.
        const fs::path attribute_rootfs = root / "attribute-rootfs";
        write_file(attribute_rootfs / "dir/file", "old");
        OverlayStaging attributes(overlay_staging_directory(attribute_rootfs, "blfs:attributes"),
                                  attribute_rootfs, {});
        attributes.reset_layers();
        const fs::path upper_directory = attributes.mounts()[0].upper / "dir";
        fs::create_directories(upper_directory);
        write_file(upper_directory / "file", "new");
        const bool stale =
            ::setxattr((attribute_rootfs / "dir").c_str(), "user.alfs.stale", "old", 3, 0) == 0;
        const bool tagged = ::setxattr(upper_directory.c_str(), "user.alfs.tag", "new", 3, 0) == 0;
        (void)attributes.merge();
        if (stale)
        {
            errno = 0;
            require(::lgetxattr((attribute_rootfs / "dir").c_str(), "user.alfs.stale", nullptr, 0) <
                            0 &&
                        errno == ENODATA,
                    "a directory merge removes destination-only attributes");
        }
        else
        {
            alfs::test::skip_check("attribute removal check needs user xattrs");
        }
        if (tagged)
        {
            std::array<char, 8> value{};
            require(::getxattr((attribute_rootfs / "dir").c_str(), "user.alfs.tag", value.data(),
                               value.size()) == 3 &&
                        std::string(value.data(), 3) == "new",
                    "a directory merge copies source attributes");
        }
        attributes.discard();
    }

    const MergedEntry *demo = find(merged, "/usr/bin/demo");
    const MergedEntry *old_tool = find(merged, "/usr/bin/old-tool");
    const MergedEntry *usr = find(merged, "/usr");
    const MergedEntry *kernel = find(merged, "/boot/vmlinuz-demo");
    require(demo != nullptr && !demo->preexisting && old_tool != nullptr && old_tool->preexisting &&
                usr != nullptr && usr->preexisting && kernel != nullptr && !kernel->preexisting,
            "the journal knows which paths are new and which were replaced");
    require(find(merged, "/usr/share/doc/keep") == nullptr &&
                find(merged, "/boot/existing") == nullptr,
            "untouched rootfs content is not attributed to the package");

    // Manifest from the merged paths.
    std::vector<std::pair<std::string, bool>> paths;
    paths.reserve(merged.size());
    for (const MergedEntry &entry : merged)
        paths.emplace_back(entry.path, entry.preexisting);
    paths.emplace_back("/sources/build/junk", false);
    fs::remove(rootfs / "usr/bin/demo-hard"); // e.g. removed by post-processing
    const PackageManifest manifest = compute_manifest_for_paths("blfs:demo", "hash", rootfs, paths,
                                                                {}, {"/sources", "/var/lib/alfs"});
    const auto tracked = [&](const std::string &path) -> const TrackedFile *
    {
        for (const TrackedFile &file : manifest.files)
            if (file.path == path)
                return &file;
        return nullptr;
    };
    require(tracked("/usr/bin/demo") != nullptr && tracked("/usr/bin/demo")->type == "file" &&
                tracked("/usr/bin/demo")->sha256.size() == 64 &&
                tracked("/usr/bin/demo")->uid == ::getuid(),
            "files are recorded with digest and real owner");
    require(tracked("/usr/bin/demo-link") != nullptr &&
                tracked("/usr/bin/demo-link")->symlink_target == "demo",
            "symlink targets are recorded");
    require(tracked("/usr/bin/old-tool") != nullptr && tracked("/usr/bin/old-tool")->preexisting,
            "replaced files stay marked as pre-existing");
    require(tracked("/usr/bin/demo-hard") == nullptr && tracked("/sources/build/junk") == nullptr,
            "vanished and excluded paths are skipped");
    require(find(merged, "/usr/bin/caf\xe9") != nullptr && tracked("/usr/bin/caf\xe9") != nullptr &&
                tracked("/usr/bin/cafe-link") != nullptr &&
                tracked("/usr/bin/cafe-link")->symlink_target == "caf\xe9",
            "the journal keeps a file name that is not UTF-8 exactly, so it is tracked");
    {
        const fs::path saved = root / "latin1-manifest.json";
        save_package_manifest(manifest, saved);
        const PackageManifest loaded = load_package_manifest(saved);
        const auto loaded_link =
            std::ranges::find(loaded.files, std::string("/usr/bin/cafe-link"), &TrackedFile::path);
        require(std::ranges::find(loaded.files, std::string("/usr/bin/caf\xe9"),
                                  &TrackedFile::path) != loaded.files.end() &&
                    loaded_link != loaded.files.end() && loaded_link->symlink_target == "caf\xe9",
                "the saved manifest keeps the name and the link target exactly");
    }

    // An interrupted merge is finished, and both attempts stay attributed.
    staging.reset_layers();
    write_file(upper / "usr/bin/second", "2");
    write_file(base / "merging", "");
    require(staging.merge_pending(), "the marker reports an interrupted merge");
    const std::vector<MergedEntry> resumed = staging.merge();
    require(find(resumed, "/usr/bin/second") != nullptr &&
                find(resumed, "/usr/bin/demo") != nullptr &&
                !find(resumed, "/usr/bin/demo")->preexisting,
            "the journal keeps the first record of every path");

    staging.discard();
    require(!fs::exists(base), "discard removes layers and journal");

    {
        // Nested submounts: the /usr layer must not merge into /usr/local, which
        // has a layer of its own, and an opaque directory must not delete
        // skipped paths (alfs-next state, other layers' mount points).
        const fs::path nested_rootfs = root / "nested-rootfs";
        write_file(nested_rootfs / "usr/local/keep", "local\n");
        write_file(nested_rootfs / "var/lib/alfs/installed.json", "{}\n");
        write_file(nested_rootfs / "var/old", "old\n");
        OverlayStaging nested(overlay_staging_directory(nested_rootfs, "blfs:nested"),
                              nested_rootfs, {"/usr", "/usr/local"});
        nested.reset_layers();
        const std::vector<OverlayMount> layers = nested.mounts();
        require(layers.size() == 3 && layers[1].destination == "/usr" &&
                    layers[2].destination == "/usr/local",
                "a layer per nested submount");
        write_file(layers[1].upper / "bin/tool", "tool\n");
        write_file(layers[1].upper / "local/stray", "belongs to the /usr/local layer\n");
        write_file(layers[2].upper / "lib/library", "library\n");
        write_file(layers[0].upper / "var/new", "new\n");
        const bool opaque =
            ::setxattr((layers[0].upper / "var").c_str(), "user.overlay.opaque", "y", 1, 0) == 0;
        fs::create_directories(layers[0].upper / "opt/tagged");
        const bool tagged = ::setxattr((layers[0].upper / "opt/tagged").c_str(), "user.alfs.tag",
                                       "kept", 4, 0) == 0;

        const std::vector<MergedEntry> nested_merged = nested.merge();
        require(read_file(nested_rootfs / "usr/bin/tool") == "tool\n" &&
                    read_file(nested_rootfs / "usr/local/lib/library") == "library\n",
                "each layer merges into its own submount");
        require(!fs::exists(nested_rootfs / "usr/local/stray") &&
                    find(nested_merged, "/usr/local/stray") == nullptr,
                "a parent submount layer skips nested submounts");
        require(fs::exists(nested_rootfs / "usr/local/keep"), "nested submount content is kept");
        if (opaque)
        {
            require(!fs::exists(nested_rootfs / "var/old") &&
                        read_file(nested_rootfs / "var/new") == "new\n",
                    "an opaque directory hides what it replaced");
            require(fs::exists(nested_rootfs / "var/lib/alfs/installed.json"),
                    "an opaque directory never deletes alfs-next state");
        }
        else
        {
            alfs::test::skip_check("opaque-directory checks need user xattrs here");
        }
        if (tagged)
        {
            std::array<char, 8> value{};
            require(::getxattr((nested_rootfs / "opt/tagged").c_str(), "user.alfs.tag",
                               value.data(), value.size()) == 4 &&
                        std::string(value.data(), 4) == "kept",
                    "a merged new directory keeps its extended attributes");
        }
        nested.discard();
    }

    {
        // A whiteout of /var, or a file replacing /var, must not delete
        // /var/lib/alfs (installed.json, manifests, the merge journal).
        const fs::path state_rootfs = root / "state-rootfs";
        write_file(state_rootfs / "var/lib/alfs/installed.json", "{}\n");
        write_file(state_rootfs / "var/old", "old\n");
        OverlayStaging whiteout(overlay_staging_directory(state_rootfs, "blfs:wo"), state_rootfs,
                                {});
        whiteout.reset_layers();
        if (make_whiteout(whiteout.mounts()[0].upper / "var"))
        {
            (void)whiteout.merge();
            require(fs::exists(state_rootfs / "var/lib/alfs/installed.json") &&
                        !fs::exists(state_rootfs / "var/old"),
                    "a whiteout keeps alfs-next state below the deleted directory");
        }
        else
        {
            alfs::test::skip_check("whiteout check needs user xattrs or mknod here");
        }
        whiteout.discard();

        OverlayStaging replace(overlay_staging_directory(state_rootfs, "blfs:replace"),
                               state_rootfs, {});
        replace.reset_layers();
        write_file(replace.mounts()[0].upper / "var", "a file now\n");
        bool refused = false;
        try
        {
            (void)replace.merge();
        }
        catch (const std::runtime_error &)
        {
            refused = true;
        }
        require(refused && fs::exists(state_rootfs / "var/lib/alfs/installed.json"),
                "a file never replaces a directory that holds alfs-next state");
        replace.discard();
    }

    check_attribute_sync_failure(root);

    // Overlay work directories are created mode 000 by the kernel.
    fs::create_directories(root / "locked/work/work");
    ::chmod((root / "locked/work/work").c_str(), 0);
    ::chmod((root / "locked/work").c_str(), 0);
    remove_tree_forcibly(root / "locked");
    require(!fs::exists(root / "locked"), "locked work directories are removable");

    remove_tree_forcibly(root);
}

/// @brief The names on the way from a rootfs to the staging directory of kLinkNode, outermost
/// first. Build steps run as root in the rootfs and can put a link in place of any of them.
constexpr std::array<std::string_view, 5> kStagingChain = {
    "var", "var/lib", "var/lib/alfs", "var/lib/alfs/overlay", "var/lib/alfs/overlay/blfs-links"};

/// @brief The entries of a staging directory a link can take the place of.
constexpr std::array<std::string_view, 5> kStagingEntries = {
    "layer-0", "layer-0/upper", "layer-0/work", "journal.jsonl", "merging"};

/// @brief Node whose staging the link cases use.
constexpr std::string_view kLinkNode = "blfs:links";

/// @brief Describes a directory tree: each entry's path, type, mode, and contents or link target.
/// @param root Directory to describe; links in it are listed, never followed.
/// @return One line per entry, sorted; empty when @p root is missing.
/// @throws std::filesystem::filesystem_error If the tree cannot be read.
std::vector<std::string> describe_tree(const fs::path &root)
{
    std::vector<std::string> lines;
    if (!fs::exists(fs::symlink_status(root)))
        return lines;
    for (const fs::directory_entry &entry : fs::recursive_directory_iterator(root))
    {
        const fs::file_status status = entry.symlink_status();
        std::string line = entry.path().lexically_relative(root).string();
        if (fs::is_symlink(status))
            line += " -> " + fs::read_symlink(entry.path()).string();
        else if (fs::is_directory(status))
            line += '/';
        else
            line += " \"" + read_file(entry.path()) + '"';
        line += std::format(" ({:o})", static_cast<unsigned>(status.permissions()));
        lines.push_back(std::move(line));
    }
    std::ranges::sort(lines);
    return lines;
}

/// @brief Joins texts with a separator.
/// @param texts Texts to join.
/// @param separator Text between two of them.
/// @return The joined text.
/// @throws std::bad_alloc If memory runs out.
std::string joined(const std::vector<std::string> &texts, std::string_view separator)
{
    std::string text;
    for (const std::string &part : texts)
    {
        if (!text.empty())
            text += separator;
        text += part;
    }
    return text;
}

/// @brief Lists how a tree described by describe_tree() changed.
/// @param before Description before.
/// @param after Description after.
/// @return `-<line>` for every entry that is gone or changed and `+<line>` for every new or
///     changed one; empty when nothing changed.
/// @throws std::bad_alloc If memory runs out.
std::string tree_changes(const std::vector<std::string> &before,
                         const std::vector<std::string> &after)
{
    std::vector<std::string> gone;
    std::ranges::set_difference(before, after, std::back_inserter(gone));
    std::vector<std::string> added;
    std::ranges::set_difference(after, before, std::back_inserter(added));
    std::vector<std::string> changes;
    changes.reserve(gone.size() + added.size());
    for (const std::string &line : gone)
        changes.push_back("-" + line);
    for (const std::string &line : added)
        changes.push_back("+" + line);
    return joined(changes, ", ");
}

/// @brief Runs a call and returns the message of the runtime error it threw.
/// @param call Callable to run.
/// @return The message, or an empty text when it threw nothing.
/// @throws None beyond what @p call throws other than std::runtime_error.
template <typename Call>
std::string error_of(const Call &call)
{
    try
    {
        call();
    }
    catch (const std::runtime_error &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Tells whether an error refuses a symbolic link.
/// @param error Error message, empty for none.
/// @return True when it names a symbolic link.
/// @throws None.
bool refuses_link(std::string_view error)
{
    return error.find("symbolic link") != std::string_view::npos;
}

/// @brief Where a link a build step planted sits.
enum class LinkPlace
{
    OnTheWay, ///< In place of a directory on the way to the staging directory (kStagingChain).
    InStaging ///< In place of an entry of the staging directory (kStagingEntries).
};

/// @brief A rootfs with a link that a build step put in place of a directory or file of
///        kLinkNode's staging, pointing at a host directory outside the rootfs.
///
/// @details The host directory holds what an operation that follows the link would find. On
/// the way: a staging directory behind the link, with a captured write
/// (`layer-0/upper/usr/bin/host-tool`), a work directory, a journal, and a merge marker. In
/// the staging: a layer (`upper/usr/bin/host-tool`, `work`), an upper directory
/// (`usr/bin/host-tool`), and a file (`host-file`), the target of a link in place of the
/// journal or the marker. A real staging then holds a captured write of its own
/// (`layer-0/upper/usr/bin/tool`) unless the link replaces the layer.
class PlantedLink
{
public:
    /// @brief Plants the link.
    /// @param link Name below the rootfs (on the way) or below the staging directory (in it).
    /// @param place Where the link sits.
    /// @throws std::filesystem::filesystem_error If the files cannot be created.
    explicit PlantedLink(std::string_view link, LinkPlace place = LinkPlace::OnTheWay)
        : root_("alfs-overlay-link")
        , rootfs_(root_ / "rootfs")
        , outside_(root_ / "outside")
        , base_(overlay_staging_directory(rootfs_, kLinkNode))
    {
        if (place == LinkPlace::OnTheWay)
        {
            const fs::path rest = base_.lexically_relative(rootfs_ / link);
            const fs::path behind = rest == "." ? outside_ : outside_ / rest;
            write_file(behind / "layer-0/upper/usr/bin/host-tool", "host");
            fs::create_directories(behind / "layer-0/work");
            write_file(behind / "journal.jsonl", R"({"p":"/usr/bin/host-tool","e":false})");
            write_file(behind / "merging", "");
            fs::create_directories((rootfs_ / link).parent_path());
            fs::create_directory_symlink(outside_, rootfs_ / link);
        }
        else
        {
            write_file(outside_ / "upper/usr/bin/host-tool", "host");
            write_file(outside_ / "usr/bin/host-tool", "host");
            fs::create_directories(outside_ / "work");
            write_file(outside_ / "host-file", "host");
            const bool layer = link.starts_with("layer-");
            if (!link.starts_with("layer-0"))
                write_file(base_ / "layer-0/upper/usr/bin/tool", "tool");
            fs::create_directories((base_ / link).parent_path());
            if (layer)
                fs::create_directory_symlink(outside_, base_ / link);
            else
                fs::create_symlink(outside_ / "host-file", base_ / link);
        }
        before_ = describe_tree(outside_);
    }

    /// @brief Returns the rootfs.
    /// @return Its path.
    /// @throws None.
    [[nodiscard]] const fs::path &rootfs() const { return rootfs_; }

    /// @brief Returns the staging directory as alfs-next names it.
    /// @return `<rootfs>/var/lib/alfs/overlay/blfs-links`.
    /// @throws None.
    [[nodiscard]] const fs::path &base() const { return base_; }

    /// @brief Describes what changed behind the link since it was planted.
    /// @return The changes in the host directory, and a host file merged into the rootfs;
    ///     empty when nothing changed.
    /// @throws std::filesystem::filesystem_error If a tree cannot be read.
    [[nodiscard]] std::string host_changes() const
    {
        std::vector<std::string> changes;
        if (std::string changed = tree_changes(before_, describe_tree(outside_)); !changed.empty())
            changes.push_back(std::move(changed));
        if (fs::exists(fs::symlink_status(rootfs_ / "usr/bin/host-tool")))
            changes.emplace_back("the rootfs got the host's usr/bin/host-tool");
        return joined(changes, ", ");
    }

private:
    alfs::test::TempDir root_;
    fs::path rootfs_;
    fs::path outside_;
    fs::path base_;
    std::vector<std::string> before_;
};

/// @brief Runs an operation that must refuse a link, once per planted link.
///
/// @param operation Name of the operation, for messages.
/// @param links Names to plant a link at, one at a time.
/// @param place Where they sit.
/// @param submounts Submounts of the staging.
/// @param run Runs the operation on a staging.
/// @return One problem per link that was not refused or that something was done behind.
/// @throws std::filesystem::filesystem_error If a fixture cannot be created.
template <typename Run>
std::vector<std::string> refusal_problems(std::string_view operation,
                                          std::span<const std::string_view> links, LinkPlace place,
                                          const std::vector<std::string> &submounts, const Run &run)
{
    std::vector<std::string> problems;
    for (const std::string_view link : links)
    {
        const PlantedLink planted(link, place);
        OverlayStaging staging(planted.base(), planted.rootfs(), submounts);
        const std::string error = error_of([&] { run(staging); });
        std::vector<std::string> findings;
        if (!refuses_link(error))
            findings.push_back(error.empty() ? "did not refuse it"
                                             : "failed otherwise (" + error + ")");
        if (const std::string changes = planted.host_changes(); !changes.empty())
            findings.push_back("changed what is behind it: " + changes);
        if (!findings.empty())
            problems.push_back(
                std::format("{} with a link at {} {}", operation, link, joined(findings, " and ")));
    }
    return problems;
}

/// @brief has_layers() finds no layers behind a link on the way to the staging directory.
void test_has_layers_link_on_the_way()
{
    std::vector<std::string> problems;
    for (const std::string_view link : kStagingChain)
    {
        const PlantedLink planted(link);
        const OverlayStaging staging(planted.base(), planted.rootfs(), {});
        if (staging.has_layers())
            problems.push_back(
                std::format("has_layers found the layers behind a link at {}", link));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief merge_pending() finds no merge marker behind a link on the way to the staging
/// directory.
void test_merge_pending_link_on_the_way()
{
    std::vector<std::string> problems;
    for (const std::string_view link : kStagingChain)
    {
        const PlantedLink planted(link);
        const OverlayStaging staging(planted.base(), planted.rootfs(), {});
        if (staging.merge_pending())
            problems.push_back(
                std::format("merge_pending found the marker behind a link at {}", link));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief ensure_layers() refuses a link on the way to the staging directory and creates
/// nothing behind it.
void test_ensure_layers_link_on_the_way()
{
    // The second layer, which the host directory lacks, shows a directory made behind a link.
    const std::vector<std::string> problems =
        refusal_problems("ensure_layers", kStagingChain, LinkPlace::OnTheWay, {"/boot"},
                         [](const OverlayStaging &staging) { staging.ensure_layers(); });
    require(problems.empty(), joined(problems, "; "));
}

/// @brief reset_layers() refuses a link on the way to the staging directory and removes
/// nothing behind it.
void test_reset_layers_link_on_the_way()
{
    const std::vector<std::string> problems =
        refusal_problems("reset_layers", kStagingChain, LinkPlace::OnTheWay, {},
                         [](OverlayStaging &staging) { staging.reset_layers(); });
    require(problems.empty(), joined(problems, "; "));
}

/// @brief merge() refuses a link on the way to the staging directory: it neither moves the
/// host's files into the rootfs nor writes a journal or marker behind the link.
void test_merge_link_on_the_way()
{
    const std::vector<std::string> problems =
        refusal_problems("merge", kStagingChain, LinkPlace::OnTheWay, {},
                         [](OverlayStaging &staging) { (void)staging.merge(); });
    require(problems.empty(), joined(problems, "; "));
}

/// @brief discard() removes nothing behind a link: it refuses one on the way to the staging
/// directory and removes one in the staging directory's own place itself.
void test_discard_link_on_the_way()
{
    std::vector<std::string> problems;
    for (const std::string_view link : kStagingChain)
    {
        const PlantedLink planted(link);
        OverlayStaging staging(planted.base(), planted.rootfs(), {});
        const std::string error = error_of([&] { staging.discard(); });
        std::vector<std::string> findings;
        if (planted.base() == planted.rootfs() / link)
        {
            if (!error.empty())
                findings.push_back("failed (" + error + ")");
            else if (fs::exists(fs::symlink_status(planted.base())))
                findings.emplace_back("kept the link");
        }
        else if (!refuses_link(error))
        {
            findings.push_back(error.empty() ? "did not refuse it"
                                             : "failed otherwise (" + error + ")");
        }
        if (const std::string changes = planted.host_changes(); !changes.empty())
            findings.push_back("changed what is behind it: " + changes);
        if (!findings.empty())
            problems.push_back(
                std::format("discard with a link at {} {}", link, joined(findings, " and ")));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief has_layers() finds no layer behind a link in place of a layer or its upper
/// directory.
void test_has_layers_link_in_staging()
{
    std::vector<std::string> problems;
    for (const std::string_view entry : std::array<std::string_view, 2>{"layer-0", "layer-0/upper"})
    {
        const PlantedLink planted(entry, LinkPlace::InStaging);
        const OverlayStaging staging(planted.base(), planted.rootfs(), {});
        if (staging.has_layers())
            problems.push_back(std::format("has_layers found a layer behind a link at {}", entry));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief ensure_layers() refuses a link in place of a layer, its upper directory, or its work
/// directory, which bwrap would otherwise mount on the host.
void test_ensure_layers_link_in_staging()
{
    const std::vector<std::string> problems =
        refusal_problems("ensure_layers", std::span(kStagingEntries).first(3), LinkPlace::InStaging,
                         {}, [](const OverlayStaging &staging) { staging.ensure_layers(); });
    require(problems.empty(), joined(problems, "; "));
}

/// @brief merge() refuses a link in place of a layer, its upper directory, the journal, or
/// the merge marker.
void test_merge_link_in_staging()
{
    const std::array<std::string_view, 4> entries = {"layer-0", "layer-0/upper", "journal.jsonl",
                                                     "merging"};
    const std::vector<std::string> problems =
        refusal_problems("merge", entries, LinkPlace::InStaging, {},
                         [](OverlayStaging &staging) { (void)staging.merge(); });
    require(problems.empty(), joined(problems, "; "));
}

/// @brief reset_layers() and discard() remove a link in place of a layer or its upper
/// directory itself, never what is behind it.
void test_removal_of_links_in_staging()
{
    std::vector<std::string> problems;
    for (const std::string_view entry : std::array<std::string_view, 2>{"layer-0", "layer-0/upper"})
    {
        {
            const PlantedLink planted(entry, LinkPlace::InStaging);
            OverlayStaging staging(planted.base(), planted.rootfs(), {});
            const std::string error = error_of([&] { staging.reset_layers(); });
            if (!error.empty())
                problems.push_back(
                    std::format("reset_layers with a link at {} failed ({})", entry, error));
            else if (!fs::is_directory(fs::symlink_status(planted.base() / entry)))
                problems.push_back(std::format(
                    "reset_layers left no directory in place of the link at {}", entry));
            if (const std::string changes = planted.host_changes(); !changes.empty())
                problems.push_back(
                    std::format("reset_layers with a link at {} changed what is behind it: {}",
                                entry, changes));
        }
        const PlantedLink planted(entry, LinkPlace::InStaging);
        OverlayStaging staging(planted.base(), planted.rootfs(), {});
        const std::string error = error_of([&] { staging.discard(); });
        if (!error.empty())
            problems.push_back(std::format("discard with a link at {} failed ({})", entry, error));
        else if (fs::exists(fs::symlink_status(planted.base())))
            problems.push_back(std::format("discard with a link at {} kept the staging", entry));
        if (const std::string changes = planted.host_changes(); !changes.empty())
            problems.push_back(std::format(
                "discard with a link at {} changed what is behind it: {}", entry, changes));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief A merge replaces a link in the rootfs where the package left a directory, a file, a
/// whiteout, or an opaque directory, and changes nothing behind the link.
void test_merge_replaces_links_in_rootfs()
{
    const alfs::test::TempDir root("alfs-overlay-destination");
    const fs::path rootfs = root / "rootfs";
    const fs::path outside = root / "outside";
    write_file(outside / "directory/kept", "host");
    write_file(outside / "file", "host");
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "opt");
    fs::create_directories(rootfs / "srv/data");
    fs::create_directory_symlink(outside / "directory", rootfs / "usr");
    fs::create_symlink(outside / "file", rootfs / "etc/demo.conf");
    fs::create_directory_symlink(outside / "directory", rootfs / "opt/app");
    fs::create_directory_symlink(outside / "directory", rootfs / "srv/data/link");
    const std::vector<std::string> before = describe_tree(outside);

    OverlayStaging staging(overlay_staging_directory(rootfs, "blfs:destination"), rootfs, {});
    staging.reset_layers();
    const fs::path upper = staging.mounts()[0].upper;
    write_file(upper / "usr/bin/tool", "tool");
    write_file(upper / "etc/demo.conf", "configured");
    const bool whiteout = make_whiteout(upper / "opt/app");
    write_file(upper / "srv/data/new", "new");
    const bool opaque =
        ::setxattr((upper / "srv/data").c_str(), "user.overlay.opaque", "y", 1, 0) == 0;
    (void)staging.merge();

    const std::string changes = tree_changes(before, describe_tree(outside));
    require(changes.empty(), "a merge changes nothing behind a link in the rootfs: " + changes);
    require(fs::is_directory(fs::symlink_status(rootfs / "usr")) &&
                read_file(rootfs / "usr/bin/tool") == "tool",
            "a captured directory replaces the link in its place");
    require(fs::is_regular_file(fs::symlink_status(rootfs / "etc/demo.conf")) &&
                read_file(rootfs / "etc/demo.conf") == "configured",
            "a captured file replaces the link in its place");
    if (whiteout)
        require(!fs::exists(fs::symlink_status(rootfs / "opt/app")),
                "a whiteout removes the link in its place itself");
    else
        alfs::test::skip_check("whiteout check needs user xattrs or mknod here");
    if (opaque)
        require(!fs::exists(fs::symlink_status(rootfs / "srv/data/link")) &&
                    read_file(rootfs / "srv/data/new") == "new",
                "an opaque directory removes a link it hides itself");
    else
        alfs::test::skip_check("opaque-directory check needs user xattrs here");
    staging.discard();
}

/// @brief A link in place of a layer's mount point, or of a directory on the way to it.
struct MountPointLink
{
    std::string_view submount; ///< In-root mount point of the layer.
    std::string_view link;     ///< In-root name the link takes the place of.
};

/// @brief The mount point links the mount point cases plant.
constexpr std::array<MountPointLink, 2> kMountPointLinks = {
    {{.submount = "/boot", .link = "boot"}, {.submount = "/usr/local", .link = "usr"}}};

/// @brief ensure_layers() refuses a link on the way to a layer's mount point, which bwrap
/// would otherwise mount as the layer's lower directory.
void test_ensure_layers_link_to_mount_point()
{
    std::vector<std::string> problems;
    for (const MountPointLink &place : kMountPointLinks)
    {
        const alfs::test::TempDir root("alfs-overlay-mount-point");
        const fs::path rootfs = root / "rootfs";
        fs::create_directories(root / "outside/local");
        fs::create_directories(rootfs);
        fs::create_directory_symlink(root / "outside", rootfs / place.link);
        const OverlayStaging staging(overlay_staging_directory(rootfs, kLinkNode), rootfs,
                                     {std::string(place.submount)});
        const std::string error = error_of([&] { staging.ensure_layers(); });
        if (!refuses_link(error))
            problems.push_back(std::format(
                "ensure_layers with a link at {} on the way to {} {}", place.link, place.submount,
                error.empty() ? "did not refuse it" : "failed otherwise (" + error + ")"));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief merge() refuses a link put on the way to a layer's mount point after the layers were
/// made, and writes nothing behind it.
void test_merge_link_to_mount_point()
{
    std::vector<std::string> problems;
    for (const MountPointLink &place : kMountPointLinks)
    {
        const alfs::test::TempDir root("alfs-overlay-mount-point");
        const fs::path rootfs = root / "rootfs";
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "local");
        fs::create_directories(rootfs / place.submount.substr(1));
        OverlayStaging staging(overlay_staging_directory(rootfs, kLinkNode), rootfs,
                               {std::string(place.submount)});
        staging.reset_layers();
        write_file(staging.mounts()[1].upper / "captured", "captured");
        // A later build step replaces the way to the mount point with a link.
        fs::remove_all(rootfs / place.link);
        fs::create_directory_symlink(outside, rootfs / place.link);
        const std::vector<std::string> before = describe_tree(outside);
        const std::string error = error_of([&] { (void)staging.merge(); });
        std::vector<std::string> findings;
        if (!refuses_link(error))
            findings.push_back(error.empty() ? "did not refuse it"
                                             : "failed otherwise (" + error + ")");
        if (const std::string changes = tree_changes(before, describe_tree(outside));
            !changes.empty())
            findings.push_back("changed what is behind it: " + changes);
        if (!findings.empty())
            problems.push_back(std::format("merge with a link at {} on the way to {} {}",
                                           place.link, place.submount, joined(findings, " and ")));
    }
    require(problems.empty(), joined(problems, "; "));
}

/// @brief reset_layers() and discard() remove the mode 000 directories the kernel leaves in an
/// overlay's work directory.
void test_removal_opens_locked_directories()
{
    const alfs::test::TempDir root("alfs-overlay-locked");
    const fs::path rootfs = root / "rootfs";
    fs::create_directories(rootfs);
    const fs::path base = overlay_staging_directory(rootfs, "blfs:locked");
    OverlayStaging staging(base, rootfs, {});
    const fs::path work = staging.mounts()[0].work;
    staging.reset_layers();
    fs::create_directories(work / "work/inner");
    ::chmod((work / "work/inner").c_str(), 0);
    ::chmod((work / "work").c_str(), 0);
    staging.reset_layers();
    require(fs::is_directory(work) && !fs::exists(fs::symlink_status(work / "work")),
            "reset_layers removes locked work directories");
    fs::create_directories(work / "work");
    ::chmod((work / "work").c_str(), 0);
    staging.discard();
    require(!fs::exists(fs::symlink_status(base)), "discard removes locked work directories");
}
} // namespace

/// @brief Runs the overlay tracking cases.
/// @param argc Argument count.
/// @param argv Case filters (see alfs::test::CaseRunner).
/// @return Zero when every selected case passed.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("layers and merge", test_layers_and_merge);
    cases.run("has_layers finds nothing behind a link on the way", test_has_layers_link_on_the_way);
    cases.run("merge_pending finds nothing behind a link on the way",
              test_merge_pending_link_on_the_way);
    cases.run("ensure_layers refuses a link on the way", test_ensure_layers_link_on_the_way);
    cases.run("reset_layers refuses a link on the way", test_reset_layers_link_on_the_way);
    cases.run("merge refuses a link on the way", test_merge_link_on_the_way);
    cases.run("discard removes nothing behind a link", test_discard_link_on_the_way);
    cases.run("has_layers finds nothing behind a link in the staging",
              test_has_layers_link_in_staging);
    cases.run("ensure_layers refuses a link in the staging", test_ensure_layers_link_in_staging);
    cases.run("merge refuses a link in the staging", test_merge_link_in_staging);
    cases.run("reset_layers and discard remove a link in the staging itself",
              test_removal_of_links_in_staging);
    cases.run("merge replaces links in the rootfs", test_merge_replaces_links_in_rootfs);
    cases.run("ensure_layers refuses a link on the way to a mount point",
              test_ensure_layers_link_to_mount_point);
    cases.run("merge refuses a link on the way to a mount point", test_merge_link_to_mount_point);
    cases.run("removal opens locked work directories", test_removal_opens_locked_directories);
    return cases.finish();
}
