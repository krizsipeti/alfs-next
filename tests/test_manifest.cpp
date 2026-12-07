#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "test_chroot_environment.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    struct TemporaryDirectory
    {
        std::filesystem::path path;

        TemporaryDirectory()
        {
            const auto stamp =
                std::chrono::steady_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path() /
                   ("alfs-next-test-manifest-" + std::to_string(stamp));
            std::filesystem::create_directories(path);
        }

        ~TemporaryDirectory()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    const alfs::runner::TrackedFile *find_entry(
        const alfs::runner::PackageManifest &manifest,
        const std::string &path)
    {
        for (const auto &entry : manifest.files)
        {
            if (entry.path == path)
                return &entry;
        }
        return nullptr;
    }

    void write_text_file(
        const std::filesystem::path &path,
        const std::string &content)
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        assert(out.good());
        out << content;
        out.close();
        assert(out.good());
    }
} // namespace

int main()
{
    using namespace alfs::runner;
    namespace fs = std::filesystem;

    const TemporaryDirectory temp_dir;
    const fs::path &temp_root = temp_dir.path;

    const fs::path rootfs = temp_root / "rootfs";
    const fs::path sources = rootfs / "sources";
    const fs::path logs = temp_root / "logs";
    fs::create_directories(rootfs / "etc");
    fs::create_directories(sources);
    fs::create_directories(rootfs / "tmp");
    fs::create_directories(logs);

    write_text_file(rootfs / "etc" / "untouched", "same\n");
    write_text_file(rootfs / "etc" / "existing", "before\n");

    const RootfsSnapshot before = take_rootfs_snapshot(rootfs, sources);

    // Ensure mtime advances on filesystems with coarse timestamp resolution.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    write_text_file(rootfs / "usr" / "bin" / "hello", "hello\n");
    fs::create_symlink("hello", rootfs / "usr" / "bin" / "hi");
    fs::create_directories(rootfs / "usr" / "share" / "doc" / "hello");
    write_text_file(rootfs / "etc" / "existing", "after-modified\n");
    write_text_file(sources / "ignored", "ignored\n");
    write_text_file(rootfs / "tmp" / "ignored", "ignored\n");

    const RootfsSnapshot after = take_rootfs_snapshot(rootfs, sources);

    const fs::path ownership_log = logs / "ownership-map.tsv";
    write_text_file(
        ownership_log,
        "/usr/bin/hello\t0\t5\n"
        "/usr/bin/hello\t1000\t1000\n");

    const PackageManifest manifest = compute_package_manifest(
        "lfs:hello",
        "deadbeef",
        rootfs,
        before,
        after,
        ownership_log);

    assert(manifest.node_id == "lfs:hello");
    assert(manifest.node_hash == "deadbeef");
    assert(find_entry(manifest, "/etc/untouched") == nullptr);
    assert(find_entry(manifest, "/sources/ignored") == nullptr);
    assert(find_entry(manifest, "/tmp/ignored") == nullptr);

    const TrackedFile *existing = find_entry(manifest, "/etc/existing");
    assert(existing != nullptr);
    assert(existing->type == "file");

    const TrackedFile *hello = find_entry(manifest, "/usr/bin/hello");
    assert(hello != nullptr);
    assert(hello->type == "file");
    assert(hello->uid == 1000);
    assert(hello->gid == 1000);
    assert(hello->sha256 ==
           "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03");

    const TrackedFile *hi = find_entry(manifest, "/usr/bin/hi");
    assert(hi != nullptr);
    assert(hi->type == "symlink");
    assert(hi->symlink_target == "hello");
    assert(hi->sha256.empty());

    const TrackedFile *doc_dir = find_entry(manifest, "/usr/share/doc/hello");
    assert(doc_dir != nullptr);
    assert(doc_dir->type == "dir");
    assert(doc_dir->size == 0);
    assert(doc_dir->sha256.empty());

    // JSON round-trip
    const fs::path manifest_path = logs / "manifests" / "lfs-hello.json";
    save_package_manifest(manifest, manifest_path);
    const PackageManifest loaded = load_package_manifest(manifest_path);
    assert(loaded.node_id == manifest.node_id);
    assert(loaded.node_hash == manifest.node_hash);
    assert(loaded.files.size() == manifest.files.size());
    for (std::size_t i = 0; i < manifest.files.size(); ++i)
    {
        assert(loaded.files[i].path == manifest.files[i].path);
        assert(loaded.files[i].type == manifest.files[i].type);
        assert(loaded.files[i].size == manifest.files[i].size);
        assert(loaded.files[i].mode == manifest.files[i].mode);
        assert(loaded.files[i].uid == manifest.files[i].uid);
        assert(loaded.files[i].gid == manifest.files[i].gid);
        assert(loaded.files[i].sha256 == manifest.files[i].sha256);
        assert(loaded.files[i].symlink_target == manifest.files[i].symlink_target);
    }

    // Executor integration: ChrootRoot generates a manifest; HostCrossUser does not.
    const fs::path exec_root = temp_root / "exec";
    const fs::path exec_rootfs = exec_root / "rootfs";
    const fs::path exec_sources = exec_rootfs / "sources";
    const fs::path exec_logs = exec_root / "logs";
    fs::create_directories(exec_rootfs);
    fs::create_directories(exec_sources);
    fs::create_directories(exec_logs);
    test_helpers::prepare_chroot_bash(exec_rootfs);

    alfs::core::PackageNode host_node;
    host_node.node_id = "lfs:host-tool";
    host_node.xml_id = "host-tool";
    host_node.name = "Host Tool";
    host_node.book = alfs::core::BookSource::LFS;
    host_node.context = alfs::core::ExecContext::HostCrossUser;
    host_node.buildable = true;
    host_node.steps = {alfs::core::BuildStep{alfs::core::CommandRole::Install, {"true"}}};

    alfs::core::PackageNode chroot_node;
    chroot_node.node_id = "lfs:chroot-tool";
    chroot_node.xml_id = "chroot-tool";
    chroot_node.name = "Chroot Tool";
    chroot_node.book = alfs::core::BookSource::LFS;
    chroot_node.context = alfs::core::ExecContext::ChrootRoot;
    chroot_node.buildable = true;
    chroot_node.steps = {
        alfs::core::BuildStep{alfs::core::CommandRole::Install, {"echo installed > /installed.txt"}}};

    alfs::core::BuildPlan plan;
    plan.nodes[host_node.node_id] = host_node;
    plan.nodes[chroot_node.node_id] = chroot_node;
    plan.execution_order = {host_node.node_id, chroot_node.node_id};

    BuildOptions opts;
    opts.rootfs_dir = exec_rootfs;
    opts.sources_dir = exec_sources;
    opts.output_file = exec_root / "out.tar.zst";
    opts.log_dir = exec_logs;
    opts.track_files = true;

    Executor executor(opts);
    assert(executor.execute_plan(plan));

    assert(!fs::exists(exec_logs / "manifests" / "lfs-host-tool.json"));
    const fs::path chroot_manifest_path =
        exec_logs / "manifests" / "lfs-chroot-tool.json";
    assert(fs::exists(chroot_manifest_path));
    const PackageManifest chroot_manifest =
        load_package_manifest(chroot_manifest_path);
    const TrackedFile *installed = find_entry(chroot_manifest, "/installed.txt");
    assert(installed != nullptr);
    assert(installed->type == "file");

    std::cout << "All package manifest tests passed!\n";
    return 0;
}
