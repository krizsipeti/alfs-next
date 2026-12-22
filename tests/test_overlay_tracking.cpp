#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OverlayTracking.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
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
} // namespace

/// @brief Verifies overlay layer layout, merging, journaling, and manifests.
/// @return Zero on success.
int main()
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
    std::cout << "Overlay tracking test passed!\n";
    return 0;
}
