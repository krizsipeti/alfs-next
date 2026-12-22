#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Version.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageExporter.hpp"
#include "alfs/runner/PackageManifest.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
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
        path = alfs::test::make_temp_dir("alfs-next-test-pkg-export");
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

/// @brief Result of executing a child process.
struct CmdResult
{
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
};

/// @brief Runs an external command with `execvp` and captures stdout, stderr, and exit code.
///
/// @param args Command and arguments.
/// @return Captured CmdResult.
/// @throws std::runtime_error If pipe, fork, or waitpid fails.
/// @brief Lists an archive like `tar --numeric-owner -tv` (mode, uid/gid, name).
///
/// @param archive Archive to list (read in-process, any compression).
/// @return One line per member.
/// @throws std::runtime_error If the archive cannot be read.
std::string list_numeric(const std::filesystem::path &archive)
{
    std::string listing;
    for (const alfs::runner::ArchiveMemberInfo &member : alfs::runner::list_archive(archive))
    {
        std::string mode = "-rwxrwxrwx";
        mode[0] = member.type == 'd'   ? 'd'
                  : member.type == 'l' ? 'l'
                  : member.type == 'h' ? 'h'
                                       : '-';
        for (int bit = 0; bit < 9; ++bit)
        {
            if ((member.mode & (0400U >> bit)) == 0)
                mode[1 + static_cast<std::size_t>(bit)] = '-';
        }
        if ((member.mode & 04000U) != 0)
            mode[3] = mode[3] == 'x' ? 's' : 'S';
        if ((member.mode & 02000U) != 0)
            mode[6] = mode[6] == 'x' ? 's' : 'S';
        if ((member.mode & 01000U) != 0)
            mode[9] = mode[9] == 'x' ? 't' : 'T';
        listing += mode + " " + std::to_string(member.uid) + "/" + std::to_string(member.gid) +
                   " " + member.name + "\n";
    }
    return listing;
}

CmdResult run_cmd(const std::vector<std::string> &args)
{
    std::array<int, 2> out_pipe{};
    std::array<int, 2> err_pipe{};
    if (pipe(out_pipe.data()) != 0 || pipe(err_pipe.data()) != 0)
        throw std::runtime_error("pipe() failed");

    const pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("fork() failed");
    if (pid == 0)
    {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);

        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        std::vector<std::string> mutable_args = args;
        for (std::string &arg : mutable_args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);

    auto read_all = [](int fd)
    {
        std::string out;
        std::array<char, 4096> buf{};
        ssize_t n = 0;
        while ((n = read(fd, buf.data(), buf.size())) > 0)
            out.append(buf.data(), static_cast<std::size_t>(n));
        close(fd);
        return out;
    };

    CmdResult res;
    res.stdout_text = read_all(out_pipe[0]);
    res.stderr_text = read_all(err_pipe[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        throw std::runtime_error("waitpid() failed");
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return res;
}

/// @brief Writes a fixture file, creating its parent directories.
/// @param p Path of the file.
/// @param content Text to write.
/// @throws std::runtime_error If the file cannot be written.
void write_file(const std::filesystem::path &p, const std::string &content)
{
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    require(out.good(), "the fixture file can be opened");
    out << content;
    out.close();
    require(out.good(), "the fixture file is written");
}
} // namespace

/// @brief Exports the tracked files of a package as each binary package format.
/// @return Zero when all checks pass.
/// @throws std::runtime_error If a check fails.
int main()
{
    using namespace alfs::runner;
    namespace fs = std::filesystem;

    const TemporaryDirectory temp_dir;
    const fs::path &root = temp_dir.path;
    const fs::path rootfs = root / "rootfs";
    const fs::path out_dir = root / "packages";

    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "usr" / "bin");
    fs::create_directories(rootfs / "usr" / "share" / "demo");
    write_file(rootfs / "etc" / "passwd", "alice:x:1000:1000::/home/alice:/bin/sh\n");
    write_file(rootfs / "etc" / "group", "alice:x:1000:\n");
    write_file(rootfs / "usr" / "bin" / "demo", "#!/bin/sh\necho hi\n");
    write_file(rootfs / "usr" / "share" / "demo" / "unreadable", "archive bytes\n");
    const fs::path unreadable_path = rootfs / "usr" / "share" / "demo" / "unreadable";
    fs::permissions(unreadable_path, static_cast<fs::perms>(04110), fs::perm_options::replace);
    struct stat unreadable_status{};
    require(stat(unreadable_path.c_str(), &unreadable_status) == 0,
            "the set-user-ID fixture can be inspected");
    require(unreadable_status.st_uid == geteuid(), "the fixture belongs to the test user");
    require((unreadable_status.st_mode & 07777) == 04110, "the fixture keeps mode 04110");
    fs::create_symlink("demo", rootfs / "usr" / "bin" / "demo-link");

    alfs::core::PackageNode node;
    node.node_id = "blfs:demo";
    node.xml_id = "demo";
    node.name = "Demo App";
    node.version = "1.2.3";
    node.book = alfs::core::BookSource::BLFS;

    PackageManifest manifest;
    manifest.node_id = node.node_id;
    manifest.node_hash = "hash123";
    manifest.files = {
        TrackedFile{.path = "/usr/bin/demo",
                    .type = "file",
                    .size = 18,
                    .mode = 0755,
                    .uid = 1000,
                    .gid = 1000,
                    .sha256 = "deadbeef",
                    .symlink_target = ""},
        TrackedFile{.path = "/usr/bin/demo-link",
                    .type = "symlink",
                    .size = 0,
                    .mode = 0777,
                    .uid = 1000,
                    .gid = 1000,
                    .sha256 = "",
                    .symlink_target = "demo"},
        TrackedFile{.path = "/usr/share/demo",
                    .type = "dir",
                    .size = 0,
                    .mode = 0755,
                    .uid = 0,
                    .gid = 0,
                    .sha256 = "",
                    .symlink_target = ""},
        TrackedFile{.path = "/usr/share/demo/unreadable",
                    .type = "file",
                    .size = 14,
                    .mode = 04110,
                    .uid = 1000,
                    .gid = 1000,
                    .sha256 = "4284d5e21e6a78d72014002b7b3273b8fb3bbe3b6920e7776261bc6ee2f7c754",
                    .symlink_target = ""}};

    // 1. TarZst
    {
        PackageExportOptions opts;
        opts.format = PackageFormat::TarZst;
        opts.output_dir = out_dir;
        opts.target_arch = "x86_64";
        const fs::path tar_zst = export_binary_package(node, manifest, rootfs, opts);
        require(fs::exists(tar_zst), "the tar.zst package is written");
        require(tar_zst.filename() == "blfs-demo-1.2.3-x86_64.tar.zst",
                "the tar.zst package is named after the node, version, and architecture");

        const std::string listing = list_numeric(tar_zst);
        require(listing.find("1000/1000") != std::string::npos,
                "the tar.zst package records the numeric owner 1000/1000");
        require(listing.find("usr/bin/demo") != std::string::npos,
                "the tar.zst package holds the program");
        require(listing.find("usr/bin/demo-link") != std::string::npos,
                "the tar.zst package holds the symbolic link");
        require(alfs::runner::read_archive_member(tar_zst, "./usr/share/demo/unreadable") ==
                    "archive bytes\n",
                "an unreadable file is packed with its contents");
        require(listing.find("---s--x---") != std::string::npos,
                "the unreadable file keeps its set-user-ID mode in the package");
        require((static_cast<unsigned int>(fs::status(unreadable_path).permissions()) & 07777U) ==
                    04110U,
                "packing leaves the rootfs file's mode alone");
    }

    // 2. Deb
    {
        PackageExportOptions opts;
        opts.format = PackageFormat::Deb;
        opts.output_dir = out_dir;
        opts.target_arch = "x86_64";
        const fs::path deb_file = export_binary_package(node, manifest, rootfs, opts);
        require(fs::exists(deb_file), "the deb package is written");
        require(deb_file.filename() == "blfs-demo_1.2.3_amd64.deb",
                "the deb package is named in Debian style");

        const CmdResult ar_res = run_cmd({"ar", "-t", deb_file.string()});
        require(ar_res.exit_code == 0, "ar lists the deb members");
        require(ar_res.stdout_text.find("debian-binary") != std::string::npos,
                "the deb has a debian-binary member");
        require(ar_res.stdout_text.find("control.tar.zst") != std::string::npos,
                "the deb has a control.tar.zst member");
        require(ar_res.stdout_text.find("data.tar.zst") != std::string::npos,
                "the deb has a data.tar.zst member");
    }

    // 2a. A 32-bit x86 system's packages carry Debian's architecture name i386.
    for (const std::string arch : {"i686", "i586"})
    {
        PackageExportOptions opts;
        opts.format = PackageFormat::Deb;
        opts.output_dir = out_dir / ("deb-" + arch);
        opts.target_arch = arch;
        const fs::path deb_file = export_binary_package(node, manifest, rootfs, opts);
        require(deb_file.filename() == "blfs-demo_1.2.3_i386.deb",
                "a " + arch + " deb package is named for i386");
        const fs::path unpacked = root / ("deb32-" + arch);
        fs::create_directories(unpacked);
        require(run_cmd({"sh", "-c", R"(cd "$1" && ar x "$2")", "sh", unpacked.string(),
                         deb_file.string()})
                        .exit_code == 0,
                "ar unpacks the " + arch + " deb");
        fs::create_directories(unpacked / "control");
        extract_archive(unpacked / "control.tar.zst", unpacked / "control");
        std::ifstream control_file(unpacked / "control" / "control");
        const std::string control((std::istreambuf_iterator<char>(control_file)),
                                  std::istreambuf_iterator<char>());
        require(control.find("\nArchitecture: i386\n") != std::string::npos,
                std::format("the {} deb's control file names i386: {}", arch, control));
    }

    // 2b. The .deb members come out whole (the payload is streamed into the
    // ar archive), and unsafe metadata cannot reach file names or fields.
    {
        PackageExportOptions opts;
        opts.format = PackageFormat::Deb;
        opts.output_dir = out_dir / "unsafe";
        opts.target_arch = "x86_64";
        alfs::core::PackageNode unsafe = node;
        unsafe.version = "../../evil\nEssential: yes";
        unsafe.name = "Demo\nDepends: evil";
        const fs::path deb_file = export_binary_package(unsafe, manifest, rootfs, opts);
        require(deb_file.parent_path() == opts.output_dir,
                "an unsafe version cannot move the deb out of the output directory");
        require(deb_file.filename() == "blfs-demo_0......evil.Essential..yes_amd64.deb",
                "the unsafe characters of the version are replaced in the file name");
        const fs::path unpacked = root / "deb-members";
        fs::create_directories(unpacked);
        require(run_cmd({"sh", "-c",
                         "cd '" + unpacked.string() + "' && ar x '" + deb_file.string() + "'"})
                        .exit_code == 0,
                "the deb members unpack");
        require(list_numeric(unpacked / "data.tar.zst").find("usr/bin/demo") != std::string::npos,
                "the unpacked data member holds the program");
        const fs::path control_dir = root / "deb-control";
        fs::create_directories(control_dir);
        extract_archive(unpacked / "control.tar.zst", control_dir);
        std::ifstream control_file(control_dir / "control");
        const std::string control((std::istreambuf_iterator<char>(control_file)),
                                  std::istreambuf_iterator<char>());
        require(control.find("\nEssential:") == std::string::npos &&
                    control.find("\nDepends:") == std::string::npos,
                "a line break in the description adds no control field");
        require(control.find("Description: Demo Depends: evil\n") != std::string::npos,
                "the description is kept on one line");
        for (const auto &entry : fs::directory_iterator(opts.output_dir))
            require(
                entry.path() == deb_file,
                "no staging file is left next to the deb"); // no staging or partial file is left

        // A manifest path with ".." is refused.
        PackageManifest escaping = manifest;
        escaping.files.push_back(TrackedFile{.path = "/usr/../../outside",
                                             .type = "file",
                                             .size = 1,
                                             .mode = 0644,
                                             .uid = 0,
                                             .gid = 0,
                                             .sha256 = "",
                                             .symlink_target = ""});
        bool refused = false;
        try
        {
            (void)export_binary_package(node, escaping, rootfs, opts);
        }
        catch (const std::runtime_error &error)
        {
            refused = std::string(error.what()).find("leaves the rootfs") != std::string::npos;
        }
        require(refused, "a manifest path with .. is refused");
    }

    // 3. Pacman
    {
        PackageExportOptions opts;
        opts.format = PackageFormat::Pacman;
        opts.output_dir = out_dir;
        opts.target_arch = "x86_64";
        const fs::path pkg_file = export_binary_package(node, manifest, rootfs, opts);
        require(fs::exists(pkg_file), "the pacman package is written");
        require(pkg_file.filename() == "blfs-demo-1.2.3-1-x86_64.pkg.tar.zst",
                "the pacman package is named in Arch style");

        const std::string listing = list_numeric(pkg_file);
        require(listing.find(".PKGINFO") != std::string::npos, "the pacman package has a .PKGINFO");
        require(listing.find("1000/1000") != std::string::npos,
                "the pacman package records the numeric owner 1000/1000");
        require(listing.find("usr/bin/demo") != std::string::npos,
                "the pacman package holds the program");
    }

    // 4. Executor + pack CLI integration
    const fs::path exec_root = root / "exec";
    const fs::path exec_rootfs = exec_root / "rootfs";
    const fs::path exec_sources = exec_rootfs / "sources";
    const fs::path exec_logs = exec_root / "logs";
    const fs::path exec_pkgs = exec_root / "pkgs";
    const fs::path exec_plan_dir = exec_root / "plan";
    fs::create_directories(exec_rootfs / "usr" / "bin");
    fs::create_directories(exec_sources);
    fs::create_directories(exec_logs);
    test_helpers::prepare_chroot_bash(exec_rootfs);

    alfs::core::PackageNode chroot_node;
    chroot_node.node_id = "lfs:hello";
    chroot_node.xml_id = "hello";
    chroot_node.name = "Hello";
    chroot_node.version = "2.12";
    chroot_node.book = alfs::core::BookSource::LFS;
    chroot_node.context = alfs::core::ExecContext::ChrootRoot;
    chroot_node.buildable = true;
    chroot_node.steps = {alfs::core::BuildStep{.role = alfs::core::CommandRole::Install,
                                               .commands = {"echo hello > /usr/bin/hello"},
                                               .allow_failure = false,
                                               .resume_unit = {}}};

    alfs::core::BuildPlan plan;
    plan.target_arch = "x86_64";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "true";
    plan.nodes[chroot_node.node_id] = chroot_node;
    plan.execution_order = {chroot_node.node_id};
    alfs::core::save_build_plan(plan, exec_plan_dir);

    BuildOptions build_opts;
    build_opts.rootfs_dir = exec_rootfs;
    build_opts.sources_dir = exec_sources;
    build_opts.output_file = exec_root / "out.tar.zst";
    build_opts.log_dir = exec_logs;
    build_opts.track_files = true;
    build_opts.package_format = PackageFormat::Deb;
    build_opts.package_dir = exec_pkgs;
    build_opts.skip_setup = true;

    require(Executor(build_opts).execute_plan(plan), "the build with automatic export succeeds");
    require(fs::exists(exec_pkgs / "lfs-hello_2.12_amd64.deb"),
            "the executor exports the built package as a deb");
    // The rootfs archive names the alfs-next version that built it.
    const std::optional<std::string> build_info =
        alfs::runner::read_archive_member(build_opts.output_file, "ALFS-BUILD.json");
    require(build_info && nlohmann::json::parse(*build_info)["tool_version"] ==
                              std::string(alfs::core::tool_version()),
            "ALFS-BUILD.json names the tool version that built the rootfs");

    const fs::path pack_out = exec_root / "pack-out";
    const CmdResult pack_res =
        run_cmd({ALFS_BUILDER_PATH, "pack", "--plan", exec_plan_dir.string(), "--rootfs",
                 exec_rootfs.string(), "--logs", exec_logs.string(), "--format", "pacman", "--out",
                 pack_out.string()});
    require(pack_res.exit_code == 0, "pack exits with success");
    require(fs::exists(pack_out / "lfs-hello-2.12-1-x86_64.pkg.tar.zst"),
            "pack writes the pacman package");

    std::cout << "All package export tests passed!\n";
    return 0;
}
