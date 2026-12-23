#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/OwnershipMap.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
using alfs::test::require;

struct TemporaryDirectory
{
    std::filesystem::path path;

    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-test-manifest");
        std::filesystem::create_directories(path);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

/// @brief Result of running a child CLI process.
struct CliResult
{
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
};

/// @brief Executes ALFS_BUILDER_PATH with arguments and captures stdout, stderr, and exit code.
///
/// @param args Command-line arguments (excluding argv[0]).
/// @return Captured exit code, stdout, and stderr.
/// @throws std::runtime_error If pipe, fork, or waitpid fails.
CliResult run_cli(const std::vector<std::string> &args)
{
    std::array<int, 2> out_pipe{};
    std::array<int, 2> err_pipe{};
    if (pipe(out_pipe.data()) != 0 || pipe(err_pipe.data()) != 0)
        throw std::runtime_error("pipe() failed in run_cli");

    const pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("fork() failed in run_cli");

    if (pid == 0)
    {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);

        std::vector<char *> argv;
        argv.reserve(args.size() + 2);
        std::string bin = ALFS_BUILDER_PATH;
        argv.push_back(bin.data());
        std::vector<std::string> mutable_args = args;
        for (std::string &arg : mutable_args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);

        execv(bin.c_str(), argv.data());
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);

    auto read_all = [](int fd)
    {
        std::string output;
        std::array<char, 4096> buffer{};
        ssize_t n = 0;
        while ((n = read(fd, buffer.data(), buffer.size())) > 0)
            output.append(buffer.data(), static_cast<std::size_t>(n));
        close(fd);
        return output;
    };

    CliResult result;
    result.stdout_text = read_all(out_pipe[0]);
    result.stderr_text = read_all(err_pipe[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        throw std::runtime_error("waitpid() failed in run_cli");
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
}

const alfs::runner::TrackedFile *find_entry(const alfs::runner::PackageManifest &manifest,
                                            const std::string &path)
{
    for (const auto &entry : manifest.files)
    {
        if (entry.path == path)
            return &entry;
    }
    return nullptr;
}

/// @brief Writes a fixture file, creating its parent directories.
/// @param path Path of the file.
/// @param content Text to write.
/// @throws std::runtime_error If the file cannot be written.
void write_text_file(const std::filesystem::path &path, const std::string &content)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    require(out.good(), "the fixture file can be opened");
    out << content;
    out.close();
    require(out.good(), "the fixture file is written");
}
} // namespace

/// @brief Checks package manifests: recorded and ignored paths, owners, modes, and links.
/// @return Zero when all checks pass.
/// @throws std::runtime_error If a check fails.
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
    write_text_file(rootfs / "usr" / "share" / "unreadable", "namespace bytes\n");

    const RootfsSnapshot before = take_rootfs_snapshot(rootfs, sources);
    fs::permissions(rootfs / "usr" / "share" / "unreadable", static_cast<fs::perms>(04110),
                    fs::perm_options::replace);
    struct stat unreadable_status{};
    require(stat((rootfs / "usr" / "share" / "unreadable").c_str(), &unreadable_status) == 0,
            "the set-user-ID fixture can be inspected");
    require(unreadable_status.st_uid == geteuid(), "the fixture belongs to the test user");
    require((unreadable_status.st_mode & 07777) == 04110, "the fixture keeps mode 04110");

    // Ensure mtime advances on filesystems with coarse timestamp resolution.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    write_text_file(rootfs / "usr" / "bin" / "hello", "hello\n");
    fs::create_symlink("hello", rootfs / "usr" / "bin" / "hi");
    // A file name in another encoding (Latin-1) and a link to it.
    write_text_file(rootfs / "usr" / "share" / "caf\xe9", "latin1\n");
    fs::create_symlink("caf\xe9", rootfs / "usr" / "share" / "cafe-link");
    fs::create_directories(rootfs / "usr" / "share" / "doc" / "hello");
    write_text_file(rootfs / "etc" / "existing", "after-modified\n");
    write_text_file(sources / "ignored", "ignored\n");
    write_text_file(rootfs / "tmp" / "ignored", "ignored\n");
    // Build tool caches in root's home belong to no package; root's own
    // startup files do.
    write_text_file(rootfs / "root" / ".cargo" / "registry" / "crate.rs", "cache\n");
    write_text_file(rootfs / "root" / ".cache" / "g-ir-scanner" / "entry", "cache\n");
    write_text_file(rootfs / "root" / ".bashrc", "alias ls='ls --color'\n");

    const RootfsSnapshot after = take_rootfs_snapshot(rootfs, sources);

    // A rootless build records owners in the rootfs's own map (the last row of a path wins).
    write_text_file(rootfs / kOwnershipMapPath, "/usr/bin/hello\t0\t5\n"
                                                "/usr/bin/hello\t1000\t1000\n");

    const PackageManifest manifest = compute_package_manifest(
        "lfs:hello", "deadbeef", rootfs, before, after, ManifestOwners::Recorded);

    require(manifest.node_id == "lfs:hello", "the manifest names its node");
    require(manifest.node_hash == "deadbeef", "the manifest records the node hash");
    require(find_entry(manifest, "/etc/untouched") == nullptr, "an untouched file is not recorded");
    require(find_entry(manifest, "/sources/ignored") == nullptr, "sources are not recorded");
    require(find_entry(manifest, "/tmp/ignored") == nullptr, "tmp is not recorded");
    require(find_entry(manifest, "/root/.cargo") == nullptr,
            "the cargo cache in root's home is not recorded");
    require(find_entry(manifest, "/root/.cargo/registry/crate.rs") == nullptr,
            "files in the cargo cache are not recorded");
    require(find_entry(manifest, "/root/.cache/g-ir-scanner/entry") == nullptr,
            "the g-ir-scanner cache is not recorded");
    require(find_entry(manifest, "/root/.bashrc") != nullptr, "root's .bashrc is recorded");
    {
        // The overlay path list leaves them out too.
        const PackageManifest listed =
            compute_manifest_for_paths("lfs:hello", "deadbeef", rootfs,
                                       {{"/root/.cargo", false},
                                        {"/root/.cargo/registry/crate.rs", false},
                                        {"/root/.bashrc", false}},
                                       {}, {});
        require(listed.files.size() == 1 && listed.files.front().path == "/root/.bashrc",
                "a path-list manifest leaves out the build caches but keeps .bashrc");

        // A manifest written before the rule still lists them: loading drops them,
        // so remove never deletes the shared cache.
        PackageManifest old_manifest = listed;
        TrackedFile cached;
        cached.path = "/root/.cargo/registry/crate.rs";
        cached.type = "file";
        old_manifest.files.insert(old_manifest.files.begin(), cached);
        const fs::path old_path = temp_root / "old-manifest.json";
        save_package_manifest(old_manifest, old_path);
        const PackageManifest reloaded = load_package_manifest(old_path);
        require(reloaded.files.size() == 1 && reloaded.files.front().path == "/root/.bashrc",
                "an older manifest loses its build cache entries on loading");
        require(is_build_cache_path("/root/.npm") && is_build_cache_path("/root/go/pkg/mod") &&
                    !is_build_cache_path("/root/.cargo-notes") && !is_build_cache_path("/root"),
                "only known build tool caches count as caches");
    }

    const TrackedFile *existing = find_entry(manifest, "/etc/existing");
    require(existing != nullptr, "a modified preexisting file is recorded");
    require(existing->type == "file", "the preexisting entry is a file");

    const TrackedFile *hello = find_entry(manifest, "/usr/bin/hello");
    require(hello != nullptr, "the installed program is recorded");
    require(hello->type == "file", "the program entry is a file");
    require(hello->uid == 1000, "the recorded owner's user is applied");
    require(hello->gid == 1000, "the recorded owner's group is applied");
    require(hello->sha256 == "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03",
            "the program's digest is recorded");

    const TrackedFile *unreadable = find_entry(manifest, "/usr/share/unreadable");
    require(unreadable != nullptr, "an unreadable file is recorded");
    require(unreadable->mode == 04110, "the unreadable file keeps its mode");
    const fs::path unreadable_path = rootfs / "usr" / "share" / "unreadable";
    require(unreadable->sha256 ==
                "26ded3202523d27b16fb1a0ae836f867e363d98e4c3a574628932d3e96fed698",
            "the unreadable file's digest is recorded");
    require((static_cast<unsigned int>(fs::status(unreadable_path).permissions()) & 07777U) ==
                04110U,
            "hashing leaves the rootfs file's mode alone");

    const TrackedFile *hi = find_entry(manifest, "/usr/bin/hi");
    require(hi != nullptr, "the symbolic link is recorded");
    require(hi->type == "symlink", "the link entry is a symlink");
    require(hi->symlink_target == "hello", "the link's target is recorded");
    require(hi->sha256.empty(), "a link has no digest");

    const TrackedFile *doc_dir = find_entry(manifest, "/usr/share/doc/hello");
    require(doc_dir != nullptr, "the documentation directory is recorded");
    require(doc_dir->type == "dir", "the directory entry is a dir");
    require(doc_dir->size == 0, "a directory has size 0");
    require(doc_dir->sha256.empty(), "a directory has no digest");

    const TrackedFile *latin1 = find_entry(manifest, "/usr/share/caf\xe9");
    const TrackedFile *latin1_link = find_entry(manifest, "/usr/share/cafe-link");
    require(latin1 != nullptr && latin1->type == "file" && latin1_link != nullptr &&
                latin1_link->symlink_target == "caf\xe9",
            "a file name that is not UTF-8 and a link to it are recorded");

    // JSON round-trip; the loop below checks that every byte of those names survives.
    const fs::path manifest_path = logs / "manifests" / "lfs-hello.json";
    save_package_manifest(manifest, manifest_path);
    {
        nlohmann::json saved;
        std::ifstream(manifest_path) >> saved;
        bool exact = false;
        for (const nlohmann::json &file : saved["files"])
        {
            if (file.value("path", std::string()) == "/usr/share/caf\xef\xbf\xbd")
                exact = file.value("path_hex", std::string()) == "2f7573722f73686172652f636166e9";
        }
        require(exact, "the manifest keeps the exact bytes of the name beside readable text");
    }
    const PackageManifest loaded = load_package_manifest(manifest_path);
    require(loaded.node_id == manifest.node_id, "the loaded manifest keeps its node");
    require(loaded.node_hash == manifest.node_hash, "the loaded manifest keeps its node hash");
    require(loaded.files.size() == manifest.files.size(), "the loaded manifest keeps every entry");
    for (std::size_t i = 0; i < manifest.files.size(); ++i)
    {
        require(loaded.files[i].path == manifest.files[i].path, "an entry keeps its path");
        require(loaded.files[i].type == manifest.files[i].type, "an entry keeps its type");
        require(loaded.files[i].size == manifest.files[i].size, "an entry keeps its size");
        require(loaded.files[i].mode == manifest.files[i].mode, "an entry keeps its mode");
        require(loaded.files[i].uid == manifest.files[i].uid, "an entry keeps its user");
        require(loaded.files[i].gid == manifest.files[i].gid, "an entry keeps its group");
        require(loaded.files[i].sha256 == manifest.files[i].sha256, "an entry keeps its digest");
        require(loaded.files[i].symlink_target == manifest.files[i].symlink_target,
                "an entry keeps its link target");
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
    host_node.steps = {alfs::core::BuildStep{.role = alfs::core::CommandRole::Install,
                                             .commands = {"true"},
                                             .allow_failure = false,
                                             .resume_unit = {}}};

    alfs::core::PackageNode chroot_node;
    chroot_node.node_id = "lfs:chroot-tool";
    chroot_node.xml_id = "chroot-tool";
    chroot_node.name = "Chroot Tool";
    chroot_node.book = alfs::core::BookSource::LFS;
    chroot_node.context = alfs::core::ExecContext::ChrootRoot;
    chroot_node.buildable = true;
    chroot_node.steps = {alfs::core::BuildStep{.role = alfs::core::CommandRole::Install,
                                               .commands = {"echo installed > /installed.txt"},
                                               .allow_failure = false,
                                               .resume_unit = {}}};

    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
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
    if (!executor.execute_plan(plan))
        throw std::runtime_error("Executor::execute_plan failed in test_manifest");

    // Manifests are stored inside the target, next to installed.json.
    require(!fs::exists(package_manifest_path(exec_rootfs, "lfs:host-tool")),
            "a host-context package gets no manifest");
    require(!fs::exists(exec_logs / "manifests"), "no manifest is stored in the logs");
    const fs::path chroot_manifest_path = package_manifest_path(exec_rootfs, "lfs:chroot-tool");
    require(fs::exists(chroot_manifest_path),
            "the chroot package's manifest is stored in the target");
    const PackageManifest chroot_manifest = load_package_manifest(chroot_manifest_path);
    const TrackedFile *installed = find_entry(chroot_manifest, "/installed.txt");
    require(installed != nullptr, "the chroot package's file is recorded");
    require(installed->type == "file", "the chroot package's entry is a file");
    for (const TrackedFile &tracked : chroot_manifest.files)
        require(!tracked.path.starts_with("/var/lib/alfs"),
                "the alfs state directory is never recorded");

    // Test uninstall_package_manifest
    const fs::path uninstall_rootfs = temp_root / "uninstall-rootfs";
    fs::create_directories(uninstall_rootfs / "usr" / "bin");
    fs::create_directories(uninstall_rootfs / "usr" / "share" / "old-pkg");
    fs::create_directories(uninstall_rootfs / "usr" / "share" / "shared-dir");

    write_text_file(uninstall_rootfs / "usr" / "bin" / "old-tool", "old\n");
    fs::create_symlink("old-tool", uninstall_rootfs / "usr" / "bin" / "old-link");
    write_text_file(uninstall_rootfs / "usr" / "share" / "old-pkg" / "data.txt", "data\n");
    write_text_file(uninstall_rootfs / "usr" / "share" / "shared-dir" / "other.txt", "other\n");
    write_text_file(uninstall_rootfs / "usr" / "bin" / "shared-bin", "shared\n");

    PackageManifest old_pkg_manifest;
    old_pkg_manifest.node_id = "lfs:old-pkg";
    old_pkg_manifest.node_hash = "oldhash";
    const std::string old_tool_sha =
        compute_file_sha256(uninstall_rootfs / "usr" / "bin" / "old-tool");
    const std::string shared_bin_sha =
        compute_file_sha256(uninstall_rootfs / "usr" / "bin" / "shared-bin");
    const std::string old_data_sha =
        compute_file_sha256(uninstall_rootfs / "usr" / "share" / "old-pkg" / "data.txt");
    old_pkg_manifest.files = {TrackedFile{.path = "/usr/bin/old-link",
                                          .type = "symlink",
                                          .size = 0,
                                          .mode = 0777,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = "",
                                          .symlink_target = "old-tool"},
                              TrackedFile{.path = "/usr/bin/old-tool",
                                          .type = "file",
                                          .size = 4,
                                          .mode = 0755,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = old_tool_sha,
                                          .symlink_target = ""},
                              TrackedFile{.path = "/usr/bin/shared-bin",
                                          .type = "file",
                                          .size = 7,
                                          .mode = 0755,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = shared_bin_sha,
                                          .symlink_target = ""},
                              TrackedFile{.path = "/usr/share/old-pkg",
                                          .type = "dir",
                                          .size = 0,
                                          .mode = 0755,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = "",
                                          .symlink_target = ""},
                              TrackedFile{.path = "/usr/share/old-pkg/data.txt",
                                          .type = "file",
                                          .size = 5,
                                          .mode = 0644,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = old_data_sha,
                                          .symlink_target = ""},
                              TrackedFile{.path = "/usr/share/shared-dir",
                                          .type = "dir",
                                          .size = 0,
                                          .mode = 0755,
                                          .uid = 0,
                                          .gid = 0,
                                          .sha256 = "",
                                          .symlink_target = ""}};

    const std::size_t removed_count =
        uninstall_package_manifest(old_pkg_manifest, uninstall_rootfs, {"/usr/bin/shared-bin"});
    require(removed_count == 4, "uninstall removes the package's four entries");
    require(!fs::exists(uninstall_rootfs / "usr" / "bin" / "old-tool"), "the program is removed");
    require(!fs::exists(fs::symlink_status(uninstall_rootfs / "usr" / "bin" / "old-link")),
            "the symbolic link is removed");
    require(!fs::exists(uninstall_rootfs / "usr" / "share" / "old-pkg" / "data.txt"),
            "the data file is removed");
    require(!fs::exists(uninstall_rootfs / "usr" / "share" / "old-pkg"),
            "the emptied directory is removed");
    require(fs::exists(uninstall_rootfs / "usr" / "bin" / "shared-bin"),
            "a file another package still lists is kept");
    require(fs::exists(uninstall_rootfs / "usr" / "share" / "shared-dir"),
            "a directory that is not empty is kept");

    // A rootfs given with a trailing slash ("--rootfs /mnt/lfs/") removes the same files.
    {
        const fs::path slash_rootfs = temp_root / "slash-rootfs";
        fs::create_directories(slash_rootfs / "usr" / "bin");
        fs::create_directories(slash_rootfs / "sources");
        write_text_file(slash_rootfs / "usr" / "bin" / "tool", "abc\n");
        write_text_file(slash_rootfs / "sources" / "pkg.tar", "tar\n");
        PackageManifest slash_manifest;
        slash_manifest.node_id = "lfs:slash";
        slash_manifest.files = {
            TrackedFile{.path = "/usr/bin/tool",
                        .type = "file",
                        .size = 4,
                        .mode = 0644,
                        .uid = 0,
                        .gid = 0,
                        .sha256 = compute_file_sha256(slash_rootfs / "usr/bin/tool"),
                        .symlink_target = ""}};
        const fs::path with_slash = fs::path(slash_rootfs.string() + "/");
        require(uninstall_package_manifest(slash_manifest, with_slash) == 1,
                "a rootfs path with a trailing slash still uninstalls");
        require(!fs::exists(slash_rootfs / "usr" / "bin" / "tool"),
                "the file is removed through the slashed rootfs path");
        // The snapshot skips sources/ also when both paths end in a slash.
        const RootfsSnapshot slash_snapshot =
            take_rootfs_snapshot(with_slash, fs::path((slash_rootfs / "sources").string() + "/"));
        require(!slash_snapshot.contains("/sources/pkg.tar"),
                "the snapshot skips sources when both paths end in a slash");
    }

    // Executor clean rebuild & conflict warning
    const fs::path rebuild_root = temp_root / "rebuild";
    const fs::path rebuild_rootfs = rebuild_root / "rootfs";
    const fs::path rebuild_sources = rebuild_rootfs / "sources";
    const fs::path rebuild_logs = rebuild_root / "logs";
    fs::create_directories(rebuild_rootfs / "usr" / "bin");
    fs::create_directories(rebuild_sources);
    fs::create_directories(rebuild_logs);
    test_helpers::prepare_chroot_bash(rebuild_rootfs);

    alfs::core::PackageNode pkg_a;
    pkg_a.node_id = "lfs:pkg-a";
    pkg_a.xml_id = "pkg-a";
    pkg_a.name = "Package A";
    pkg_a.book = alfs::core::BookSource::LFS;
    pkg_a.context = alfs::core::ExecContext::ChrootRoot;
    pkg_a.buildable = true;
    pkg_a.version = "1.0";
    // A first install gets no reinstall variables (see the same-version rebuild below).
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"[[ -z ${PIP_FORCE_REINSTALL+set} ]]",
                     "echo v1 > /usr/bin/v1-only && echo common-a > /usr/bin/common"},
        .allow_failure = false,
        .resume_unit = {}}};

    const auto init_test_plan = [](alfs::core::BuildPlan &p)
    {
        p.profile = "lfs";
        p.host_requirements_book = "lfs";
        p.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    };

    alfs::core::BuildPlan plan_a1;
    init_test_plan(plan_a1);
    plan_a1.nodes[pkg_a.node_id] = pkg_a;
    plan_a1.execution_order = {pkg_a.node_id};

    BuildOptions rebuild_opts;
    rebuild_opts.rootfs_dir = rebuild_rootfs;
    rebuild_opts.sources_dir = rebuild_sources;
    rebuild_opts.output_file = rebuild_root / "out.tar.zst";
    rebuild_opts.log_dir = rebuild_logs;
    rebuild_opts.track_files = true;
    rebuild_opts.resume = true;

    if (!Executor(rebuild_opts).execute_plan(plan_a1))
        throw std::runtime_error("plan_a1 execution failed");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "v1-only"),
            "the first version installs its own file");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "common"),
            "the first version installs the common file");

    pkg_a.version = "2.0";
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"echo v2 > /usr/bin/v2-only && echo common-a > /usr/bin/common"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_a2;
    init_test_plan(plan_a2);
    plan_a2.nodes[pkg_a.node_id] = pkg_a;
    plan_a2.execution_order = {pkg_a.node_id};
    if (!Executor(rebuild_opts).execute_plan(plan_a2))
        throw std::runtime_error("plan_a2 execution failed");

    require(!fs::exists(rebuild_rootfs / "usr" / "bin" / "v1-only"),
            "a clean rebuild removes the file the new version no longer installs");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "v2-only"),
            "the new version installs its own file");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "common"), "the common file stays");
    const PackageManifest pkg_a_v2_manifest =
        load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
    require(find_entry(pkg_a_v2_manifest, "/usr/bin/v1-only") == nullptr,
            "the new manifest drops the old version's file");
    require(find_entry(pkg_a_v2_manifest, "/usr/bin/v2-only") != nullptr,
            "the new manifest lists the new version's file");
    require(find_entry(pkg_a_v2_manifest, "/usr/bin/common") != nullptr,
            "the new manifest lists the common file");

    // The rebuilt package wrote /usr/bin/common again: it stays its own file,
    // not one it merely modified (which uninstall would keep forever).
    require(!find_entry(pkg_a_v2_manifest, "/usr/bin/common")->preexisting,
            "a file the rebuild wrote again is not preexisting");

    // A failed full rebuild keeps the previous install: its files stay in place
    // during the build (a rebuilt tool can still run) and after the failure.
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"test -f /usr/bin/v2-only && echo v3 > /usr/bin/v3-only && false"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_a3;
    init_test_plan(plan_a3);
    plan_a3.nodes[pkg_a.node_id] = pkg_a;
    plan_a3.execution_order = {pkg_a.node_id};
    {
        const std::ostringstream quiet_err;
        std::streambuf *saved_err = std::cerr.rdbuf(quiet_err.rdbuf());
        const bool failed_rebuild_ok = Executor(rebuild_opts).execute_plan(plan_a3);
        std::cerr.rdbuf(saved_err);
        require(!failed_rebuild_ok, "a failed rebuild fails the build");
    }
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "v2-only"),
            "a failed rebuild keeps the previous version's file");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "common"),
            "a failed rebuild keeps the common file");
    {
        const PackageManifest kept =
            load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
        require(find_entry(kept, "/usr/bin/v2-only") != nullptr,
                "a failed rebuild keeps the previous manifest");
        require(find_entry(kept, "/usr/bin/v3-only") == nullptr,
                "the failed version's file is not recorded");
    }
    // Snapshot tracking leaves the failed attempt's writes in place; an overlay does not.
    fs::remove(rebuild_rootfs / "usr" / "bin" / "v3-only");

    // Snapshot tracking: a file reinstalled with its old mtime and size
    // (`cp -p`, `install -p`) still belongs to the new install and is kept.
    test_helpers::copy_host_program(rebuild_rootfs, "cp");
    test_helpers::copy_host_program(rebuild_rootfs, "rm");
    fs::last_write_time(rebuild_rootfs / "usr" / "bin" / "v2-only",
                        fs::file_time_type::clock::now() - std::chrono::hours(24 * 365));
    const auto preserved_mtime = fs::last_write_time(rebuild_rootfs / "usr" / "bin" / "v2-only");
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"cp -p /usr/bin/v2-only /tmp/v2-only && rm /usr/bin/v2-only && "
                     "cp -p /tmp/v2-only /usr/bin/v2-only && echo common-a > /usr/bin/common"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_a4;
    init_test_plan(plan_a4);
    plan_a4.nodes[pkg_a.node_id] = pkg_a;
    plan_a4.execution_order = {pkg_a.node_id};
    {
        BuildOptions snapshot_rebuild_opts = rebuild_opts;
        snapshot_rebuild_opts.tracking_method = TrackingMethod::Snapshot;
        if (!Executor(snapshot_rebuild_opts).execute_plan(plan_a4))
            throw std::runtime_error("plan_a4 execution failed");
    }
    require(fs::last_write_time(rebuild_rootfs / "usr" / "bin" / "v2-only") == preserved_mtime,
            "a snapshot-tracked reinstall keeps the old modification time");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "v2-only"),
            "the reinstalled file is in place");
    {
        const PackageManifest reinstalled =
            load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
        require(find_entry(reinstalled, "/usr/bin/v2-only") != nullptr,
                "the reinstall records the file");
        require(!find_entry(reinstalled, "/usr/bin/v2-only")->preexisting,
                "a file the reinstall copied with its old time is not preexisting");
        require(find_entry(reinstalled, "/usr/bin/common") != nullptr,
                "the reinstall records the common file");
    }

    // A same-version rebuild whose installer leaves files in place (CMake's
    // "Up-to-date", pip's "Requirement already satisfied", a configuration
    // file installed only when missing) keeps them, on disk and in its
    // manifest, and its installers are told to write every file.
    fs::create_directories(rebuild_rootfs / "var" / "lib" / "pkg-a");
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands =
            {"[[ $CMAKE_INSTALL_ALWAYS$EU_INSTALL_ALWAYS_COPY == 11 ]]",
             "[[ $PIP_FORCE_REINSTALL$PIP_NO_DEPS == 11 ]]",
             "[[ \"$(< /usr/bin/common)\" == common-a ]] || echo common-a > /usr/bin/common",
             "[[ -e /etc/pkg-a.conf ]] || echo conf > /etc/pkg-a.conf",
             "[[ -e /var/lib/pkg-a/seed ]] || echo seed > /var/lib/pkg-a/seed",
             "echo old > /var/lib/pkg-a/old-state && echo extra > /usr/bin/v2-extra",
             "echo v2 > /usr/bin/v2-only"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_a5;
    init_test_plan(plan_a5);
    plan_a5.nodes[pkg_a.node_id] = pkg_a;
    plan_a5.execution_order = {pkg_a.node_id};
    if (!Executor(rebuild_opts).execute_plan(plan_a5))
        throw std::runtime_error("plan_a5 execution failed");
    require(fs::exists(rebuild_rootfs / "usr" / "bin" / "common"),
            "a same-version rebuild keeps a file its installer left in place");
    {
        const PackageManifest same_version =
            load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
        require(find_entry(same_version, "/usr/bin/common") != nullptr,
                "the kept file stays in the rebuild's manifest");
        require(find_entry(same_version, "/etc/pkg-a.conf") != nullptr &&
                    find_entry(same_version, "/var/lib/pkg-a/seed") != nullptr,
                "the files the rebuild created are recorded");
        const std::ifstream log_file(rebuild_logs / "packages" / "lfs-pkg-a.log");
        std::ostringstream log_text;
        log_text << log_file.rdbuf();
        const std::string log = log_text.str();
        require(log.find("kept from the previous install") != std::string::npos &&
                    log.find("/usr/bin/common") != std::string::npos,
                "the package log lists the kept file: " + log);
    }

    // A new version drops the files it did not write, except configuration
    // and state below /etc and /var, which installers create only when
    // missing; an entry that is gone is not kept. (The `files` and `owner`
    // checks below expect /usr/bin/v2-only and /usr/bin/common afterwards.)
    pkg_a.version = "2.1";
    pkg_a.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"[[ -e /etc/pkg-a.conf ]] || echo conf > /etc/pkg-a.conf",
                     "[[ -e /var/lib/pkg-a/seed ]] || echo seed > /var/lib/pkg-a/seed",
                     "rm /var/lib/pkg-a/old-state",
                     "echo common-a > /usr/bin/common && echo v2 > /usr/bin/v2-only"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_a6;
    init_test_plan(plan_a6);
    plan_a6.nodes[pkg_a.node_id] = pkg_a;
    plan_a6.execution_order = {pkg_a.node_id};
    if (!Executor(rebuild_opts).execute_plan(plan_a6))
        throw std::runtime_error("plan_a6 execution failed");
    require(!fs::exists(rebuild_rootfs / "usr" / "bin" / "v2-extra"),
            "a new version removes a file it no longer installs");
    require(fs::exists(rebuild_rootfs / "etc" / "pkg-a.conf") &&
                fs::exists(rebuild_rootfs / "var" / "lib" / "pkg-a" / "seed"),
            "a new version keeps configuration and state it did not write again");
    {
        const PackageManifest new_version =
            load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
        require(find_entry(new_version, "/etc/pkg-a.conf") != nullptr &&
                    find_entry(new_version, "/var/lib/pkg-a/seed") != nullptr,
                "the kept configuration and state stay in the manifest");
        require(find_entry(new_version, "/var/lib/pkg-a/old-state") == nullptr,
                "a file the new version deleted is not kept in the manifest");
        require(find_entry(new_version, "/usr/bin/v2-extra") == nullptr &&
                    find_entry(new_version, "/usr/bin/v2-only") != nullptr,
                "the manifest lists the new version's files only");
    }

    alfs::core::PackageNode pkg_b;
    pkg_b.node_id = "lfs:pkg-b";
    pkg_b.xml_id = "pkg-b";
    pkg_b.name = "Package B";
    pkg_b.book = alfs::core::BookSource::LFS;
    pkg_b.context = alfs::core::ExecContext::ChrootRoot;
    pkg_b.buildable = true;
    PackageManifest pkg_a_with_usr_aliases =
        load_package_manifest(package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));
    for (const std::string path : {"/bin", "/lib", "/lib64", "/sbin"})
        pkg_a_with_usr_aliases.files.push_back(TrackedFile{.path = path,
                                                           .type = "symlink",
                                                           .size = 0,
                                                           .mode = 0777,
                                                           .uid = 0,
                                                           .gid = 0,
                                                           .sha256 = "",
                                                           .symlink_target = "usr"});
    save_package_manifest(pkg_a_with_usr_aliases,
                          package_manifest_path(rebuild_rootfs, "lfs:pkg-a"));

    pkg_b.steps = {alfs::core::BuildStep{
        .role = alfs::core::CommandRole::Install,
        .commands = {"echo ready > /root/aliases-ready; "
                     // Bounded busy wait: the test chroot only has bash (no sleep).
                     "_alfs_wait=0; while [ ! -e /root/aliases-continue ] && "
                     "[ $_alfs_wait -lt 5000000 ]; do _alfs_wait=$((_alfs_wait + 1)); done; "
                     "echo common-b > /usr/bin/common"},
        .allow_failure = false,
        .resume_unit = {}}};
    alfs::core::BuildPlan plan_b;
    init_test_plan(plan_b);
    plan_b.nodes[pkg_b.node_id] = pkg_b;
    plan_b.execution_order = {pkg_b.node_id};

    const std::array<std::pair<std::string, std::string>, 4> merged_usr_aliases = {
        {{"bin", "usr/bin"}, {"lib", "usr/lib"}, {"lib64", "usr/lib64"}, {"sbin", "usr/sbin"}}};
    bool aliases_installed = false;
    std::thread alias_setup(
        [&]()
        {
            const fs::path ready = rebuild_rootfs / "root" / "aliases-ready";
            const fs::path proceed = rebuild_rootfs / "root" / "aliases-continue";
            for (int attempt = 0; attempt < 1000 && !fs::exists(ready); ++attempt)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!fs::exists(ready))
            {
                write_text_file(proceed, "continue\n");
                return;
            }
            for (const auto &[alias, target] : merged_usr_aliases)
            {
                std::error_code ec;
                fs::remove_all(rebuild_rootfs / alias, ec);
                fs::create_symlink(target, rebuild_rootfs / alias);
            }
            aliases_installed = true;
            write_text_file(proceed, "continue\n");
        });

    const std::ostringstream captured_cerr;
    std::streambuf *old_cerr = std::cerr.rdbuf(captured_cerr.rdbuf());
    // This scenario changes the rootfs from the host while the package runs
    // (usr-merge aliases appear mid-build). Only snapshot tracking can observe
    // that: an overlay deliberately isolates the package from such changes,
    // and the host would never see /root/aliases-ready in its upper layer.
    BuildOptions snapshot_opts = rebuild_opts;
    snapshot_opts.tracking_method = TrackingMethod::Snapshot;
    const bool pkg_b_ok = Executor(snapshot_opts).execute_plan(plan_b);
    std::cerr.rdbuf(old_cerr);
    alias_setup.join();
    require(pkg_b_ok, "the second package builds");
    require(aliases_installed, "the merged /usr aliases are installed");

    const std::string err_output = captured_cerr.str();
    require(err_output.find("[WARN] File conflict:") != std::string::npos,
            "a file both packages install is reported as a conflict");
    require(err_output.find("lfs:pkg-b") != std::string::npos,
            "the conflict names the second package");
    require(err_output.find("lfs:pkg-a") != std::string::npos,
            "the conflict names the first package");
    for (const std::string_view alias : {"/bin", "/lib", "/lib64", "/sbin"})
        require(err_output.find("File conflict: " + std::string(alias)) == std::string::npos,
                "the merged /usr aliases are no conflict");

    // CLI integration tests for `files` and `owner`
    const CliResult files_ok = run_cli({"files", "lfs:pkg-a", "--rootfs", rebuild_rootfs.string(),
                                        "--logs", rebuild_logs.string()});
    require(files_ok.exit_code == 0, "files exits with success");
    require(files_ok.stdout_text.find("Package: lfs:pkg-a") != std::string::npos,
            "files names the package");
    require(files_ok.stdout_text.find("/usr/bin/v2-only") != std::string::npos,
            "files lists the current version's file");
    require(files_ok.stdout_text.find("/usr/bin/common") != std::string::npos,
            "files lists the common file");
    require(files_ok.stdout_text.find("/usr/bin/v1-only") == std::string::npos,
            "files leaves out the removed version's file");

    const CliResult files_json = run_cli({"files", "lfs:pkg-a", "--rootfs", rebuild_rootfs.string(),
                                          "--logs", rebuild_logs.string(), "--json"});
    require(files_json.exit_code == 0, "files --json exits with success");
    const nlohmann::json parsed_files_json = nlohmann::json::parse(files_json.stdout_text);
    require(parsed_files_json.at("node_id").get<std::string>() == "lfs:pkg-a",
            "files --json names the package");

    const CliResult files_missing =
        run_cli({"files", "lfs:nonexistent", "--rootfs", rebuild_rootfs.string(), "--logs",
                 rebuild_logs.string()});
    require(files_missing.exit_code == 1, "files for an unknown package fails");

    const CliResult owner_common =
        run_cli({"owner", "/usr/bin/common", "--rootfs", rebuild_rootfs.string(), "--logs",
                 rebuild_logs.string()});
    require(owner_common.exit_code == 0, "owner exits with success for a shared file");
    require(owner_common.stdout_text.find("lfs:pkg-a") != std::string::npos,
            "owner names the first package");
    require(owner_common.stdout_text.find("lfs:pkg-b") != std::string::npos,
            "owner names the second package");

    const CliResult owner_norm =
        run_cli({"owner", "usr/bin/v2-only/", "--rootfs", rebuild_rootfs.string(), "--logs",
                 rebuild_logs.string()});
    require(owner_norm.exit_code == 0,
            "owner accepts a path without a leading slash and with a trailing one");
    require(owner_norm.stdout_text.find("lfs:pkg-a: /usr/bin/v2-only (file)") != std::string::npos,
            "owner shows the normalized path and its type");

    const CliResult owner_none =
        run_cli({"owner", "/usr/bin/unowned", "--rootfs", rebuild_rootfs.string(), "--logs",
                 rebuild_logs.string()});
    require(owner_none.exit_code == 1, "owner fails for an unowned path");
    require(owner_none.stdout_text.find("No package manifest owns: /usr/bin/unowned") !=
                std::string::npos,
            "owner says no manifest owns the path");

    std::cout << "All package manifest tests passed!\n";
    return 0;
}
