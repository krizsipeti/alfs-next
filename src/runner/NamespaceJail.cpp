#include "alfs/runner/NamespaceJail.hpp"

#include "alfs/core/ChildDescriptors.hpp"
#include "alfs/core/ErrnoText.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "NamespaceJailDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Checks whether the chroot has a shell and dynamic loader for LD_PRELOAD.
///
/// @param rootfs Target root filesystem bound as the chroot.
/// @return True when a supported shell and a recognizable loader are present.
/// @throws None.
bool supports_dynamic_preload(const std::filesystem::path &rootfs)
{
    const std::array<std::filesystem::path, 4> shells = {
        rootfs / "bin" / "sh", rootfs / "bin" / "bash", rootfs / "usr" / "bin" / "sh",
        rootfs / "usr" / "bin" / "bash"};
    const bool shell_present =
        std::ranges::any_of(shells,
                            [](const std::filesystem::path &shell)
                            {
                                std::error_code error;
                                return std::filesystem::is_regular_file(shell, error) ||
                                       std::filesystem::is_symlink(shell, error);
                            });
    if (!shell_present)
        return false;

    const std::array<std::filesystem::path, 4> library_directories = {
        rootfs / "lib", rootfs / "lib64", rootfs / "usr" / "lib", rootfs / "usr" / "lib64"};
    for (const std::filesystem::path &directory : library_directories)
    {
        std::error_code error;
        std::filesystem::directory_iterator current(
            directory, std::filesystem::directory_options::skip_permission_denied, error);
        if (error)
            continue;

        const std::filesystem::directory_iterator end;
        while (current != end)
        {
            const std::string filename = current->path().filename().string();
            const bool loader_name = filename.starts_with("ld-linux") ||
                                     filename.starts_with("ld-musl") ||
                                     filename.starts_with("ld-") || filename == "ld.so" ||
                                     filename.starts_with("ld64.so");
            if (loader_name)
            {
                std::error_code exists_error;
                if (std::filesystem::exists(current->path(), exists_error) && !exists_error)
                    return true;
            }

            current.increment(error);
            if (error)
                break;
        }
    }
    return false;
}

/// @brief Keeps a looked-up preload library, warning when it is missing.
///
/// @param path Result of the lookup; empty when nothing was found.
/// @param description What is missing, such as `Rootless ownership recorder <name>`.
/// @param consequence What the build does without it.
/// @return @p path, or no value when it is empty.
/// @throws None; a missing library falls back to running without it.
std::optional<std::filesystem::path> found_or_warn(std::filesystem::path path,
                                                   std::string_view description,
                                                   std::string_view consequence)
{
    if (!path.empty())
        return path;
    std::cerr << "[WARN] " << description
              << " was not found next to alfs-builder or in its install directory; " << consequence
              << ".\n";
    return std::nullopt;
}

/// @brief Returns the per-process ownership recorder for an ABI, warning once when missing.
///
/// @param abi Programs of the chroot steps.
/// @return The prebuilt library path, or no value when it cannot be found.
/// @throws None; a missing recorder falls back to running without LD_PRELOAD.
const std::optional<std::filesystem::path> &cached_chown_shim(TargetAbi abi)
{
    if (abi == TargetAbi::Ia32)
    {
        static const std::optional<std::filesystem::path> x86_32 =
            found_or_warn(ownership_recorder_path(TargetAbi::Ia32),
                          std::string("32-bit rootless ownership recorder ") + kLib32Directory +
                              "/" + kOwnershipRecorderName,
                          "staged files will be owned by root");
        return x86_32;
    }
    static const std::optional<std::filesystem::path> native =
        found_or_warn(ownership_recorder_path(),
                      std::string("Rootless ownership recorder ") + kOwnershipRecorderName,
                      "staged files will be owned by root");
    return native;
}

/// @brief Returns the per-process 32-bit machine name shim, warning once when missing.
///
/// @return The prebuilt library path, or no value when it cannot be found.
/// @throws None; without the shim, chroot steps see the personality's machine name.
const std::optional<std::filesystem::path> &cached_machine_name_shim()
{
    static const std::optional<std::filesystem::path> library = found_or_warn(
        machine_name_shim_path(),
        std::string("Machine name shim ") + kLib32Directory + "/" + kMachineNameShimName,
        "chroot steps see the machine name i686");
    return library;
}

/// @brief Prepares a private regular file for chroot ownership records.
///
/// @param path Host-side path used by the build's ownership map.
/// @return Absolute normalized path to the prepared file.
/// @throws std::runtime_error If the file cannot be safely opened and restricted.
std::filesystem::path prepare_ownership_log(const std::filesystem::path &path)
{
    const std::filesystem::path absolute_path = std::filesystem::absolute(path).lexically_normal();
    std::filesystem::create_directories(absolute_path.parent_path());
    const int descriptor =
        ::open(absolute_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
               S_IRUSR | S_IWUSR);
    if (descriptor < 0)
        throw std::runtime_error("Unable to open ownership log " + absolute_path.string() + ": " +
                                 core::errno_text(errno));

    struct stat status{};
    const int stat_result = fstat(descriptor, &status);
    const int permission_result = fchmod(descriptor, S_IRUSR | S_IWUSR);
    const int close_result = ::close(descriptor);
    if (stat_result != 0 || !S_ISREG(status.st_mode) || permission_result != 0 || close_result != 0)
    {
        throw std::runtime_error("Ownership log must be a writable regular file: " +
                                 absolute_path.string());
    }
    return absolute_path;
}
/// @brief Removes an empty mount point created in the rootfs for one run.
class ScopedMountPoint
{
public:
    /// @brief Takes over a mount point created for this run.
    /// @param path Host path of the empty file.
    /// @throws None.
    explicit ScopedMountPoint(std::filesystem::path path)
        : path_(std::move(path))
    {
    }
    ScopedMountPoint(const ScopedMountPoint &) = delete;
    ScopedMountPoint &operator=(const ScopedMountPoint &) = delete;
    ScopedMountPoint(ScopedMountPoint &&) = delete;
    ScopedMountPoint &operator=(ScopedMountPoint &&) = delete;

    /// @brief Removes the file unless something wrote to it.
    /// @throws None.
    ~ScopedMountPoint()
    {
        // lstat: a link put in its place is never followed.
        struct stat info{};
        if (::lstat(path_.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 0)
            (void)::unlink(path_.c_str());
    }

private:
    std::filesystem::path path_;
};

/// @brief Chooses where the chroot sees a preload library.
///
/// @details Host AppArmor profiles that attach by path (Ubuntu's `locale`
/// and `hostname`) also confine the target's programs of that name in the
/// sandbox; they may map libraries from `/usr/lib/**.so*`, not from `/tmp`.
/// So the library goes to `/usr/lib/<file_name>` (ldconfig ignores names
/// without `lib`) on an empty mount point created for the run and removed
/// afterwards, as is an empty one a crashed run left behind. Without a real
/// `/usr/lib` directory, or when a non-empty file has that name, it stays in
/// the sandbox's `/tmp`.
///
/// @param rootfs Normalized rootfs path.
/// @param file_name Hidden file name, such as `.alfs-chown-shim.so`.
/// @param mount_point Receives the mount point to remove after the run.
/// @return In-chroot path of the library; `/tmp/<file_name>` when the mount
///         point cannot be created (for example a read-only `/usr/lib`).
/// @throws None.
std::string preload_destination(const std::filesystem::path &rootfs, std::string_view file_name,
                                std::optional<ScopedMountPoint> &mount_point)
{
    std::string fallback = "/tmp/" + std::string(file_name);
    std::error_code error;
    if (!std::filesystem::is_directory(
            std::filesystem::symlink_status(rootfs / "usr" / "lib", error)))
        return fallback;
    const std::filesystem::path target = rootfs / "usr" / "lib" / file_name;
    const std::filesystem::file_status status = std::filesystem::symlink_status(target, error);
    if (!std::filesystem::exists(status))
    {
        const int descriptor =
            ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (descriptor < 0)
            return fallback;
        ::close(descriptor);
    }
    else if (!std::filesystem::is_regular_file(status) ||
             std::filesystem::file_size(target, error) != 0 || error)
        return fallback;
    mount_point.emplace(target);
    return "/usr/lib/" + std::string(file_name);
}

/// @brief Chooses where the chroot sees the ownership recorder.
///
/// @param rootfs Normalized rootfs path.
/// @param mount_point Receives the mount point to remove after the run.
/// @return `/usr/lib/.alfs-chown-shim.so`, or `/tmp/.alfs-chown-shim.so` (see
///         preload_destination()).
/// @throws None.
std::string ownership_shim_destination(const std::filesystem::path &rootfs,
                                       std::optional<ScopedMountPoint> &mount_point)
{
    return preload_destination(rootfs, ".alfs-chown-shim.so", mount_point);
}

/// @brief Chooses where the chroot sees the machine name shim.
///
/// @param rootfs Normalized rootfs path.
/// @param mount_point Receives the mount point to remove after the run.
/// @return `/usr/lib/.alfs-uname-shim.so`, or `/tmp/.alfs-uname-shim.so` (see
///         preload_destination()).
/// @throws None.
std::string machine_name_shim_destination(const std::filesystem::path &rootfs,
                                          std::optional<ScopedMountPoint> &mount_point)
{
    return preload_destination(rootfs, ".alfs-uname-shim.so", mount_point);
}

/// @brief The preload libraries of one chroot run, as host paths.
struct PreloadLibraries
{
    /// @brief Ownership recorder (rootless ChrootRoot steps with an ownership map).
    std::optional<std::filesystem::path> ownership;
    /// @brief Machine name shim (chroot steps of a plan for another 32-bit machine than i686).
    std::optional<std::filesystem::path> machine_name;
};

/// @brief Prepends libraries to the commands' `LD_PRELOAD`.
/// @param env Environment of the commands.
/// @param libraries In-chroot paths, in preload order.
/// @throws std::bad_alloc If the value cannot be built.
void prepend_preload(std::map<std::string, std::string> &env,
                     const std::vector<std::string> &libraries)
{
    if (libraries.empty())
        return;
    std::string preload;
    for (const std::string &library : libraries)
        preload += (preload.empty() ? "" : ":") + library;
    const auto existing = env.find("LD_PRELOAD");
    if (existing == env.end() || existing->second.empty())
        env["LD_PRELOAD"] = preload;
    else
        existing->second = preload + ":" + existing->second;
}

/// @brief Bubblewrap arguments that give a networked chroot run the host's DNS settings.
struct ResolverBind
{
    /// @brief `--ro-bind` arguments; empty when the host has no resolver file.
    std::vector<std::string> args;
    /// @brief Empty mount point created in the rootfs, to remove after the run.
    std::optional<std::filesystem::path> created;
};

/// @brief Plans the bind of the host's `/etc/resolv.conf` into a chroot.
///
/// @details The target's own file is never written: a regular file is
/// covered by the bind; a symbolic link into `/run` (a tmpfs in the sandbox)
/// is served at its destination; a missing file gets an empty mount point
/// that the caller removes after the run.
///
/// @param rootfs Normalized rootfs path.
/// @return Arguments to append after `/run` is mounted.
/// @throws std::runtime_error If the mount point cannot be created.
ResolverBind resolver_bind(const std::filesystem::path &rootfs)
{
    std::error_code error;
    const std::filesystem::path host = std::filesystem::canonical("/etc/resolv.conf", error);
    if (error || !std::filesystem::is_regular_file(host, error))
        return {};
    const std::filesystem::path target = rootfs / "etc" / "resolv.conf";
    const std::filesystem::file_status status = std::filesystem::symlink_status(target, error);
    std::filesystem::path destination = "/etc/resolv.conf";
    ResolverBind bind;
    if (std::filesystem::is_symlink(status))
    {
        const std::filesystem::path link = std::filesystem::read_symlink(target, error);
        const std::filesystem::path resolved =
            (std::filesystem::path("/etc") / link).lexically_normal();
        const std::filesystem::path relative = resolved.lexically_relative("/run");
        // A file below /run; a link to /run itself would cover the whole directory.
        if (!relative.empty() && relative != "." && *relative.begin() != "..")
            destination = resolved;
        else if (relative == "." ||
                 !std::filesystem::exists(rootfs / resolved.relative_path(), error))
            return {};
    }
    else if (!std::filesystem::exists(status))
    {
        std::filesystem::create_directories(target.parent_path(), error);
        const int descriptor =
            ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (descriptor < 0)
            throw std::runtime_error("Unable to create the resolver mount point " +
                                     target.string() + ": " + core::errno_text(errno));
        ::close(descriptor);
        bind.created = target;
    }
    bind.args = {"--ro-bind", host.string(), destination.string()};
    return bind;
}
} // namespace

NamespaceJail::NamespaceJail(std::filesystem::path rootfs_dir,
                             std::filesystem::path ownership_log_path,
                             std::filesystem::path sources_dir, bool live_system)
    : rootfs_dir_(std::move(rootfs_dir))
    , ownership_log_path_(std::move(ownership_log_path))
    , sources_dir_(std::move(sources_dir))
    , live_system_(live_system)
{
}

void NamespaceJail::set_overlay_mounts(std::vector<OverlayMount> mounts)
{
    overlay_mounts_ = std::move(mounts);
}

void NamespaceJail::set_target_arch(std::string_view target_arch)
{
    target_abi_ = target_abi_for_arch(target_arch);
    machine_name_.clear();
    // PER_LINUX32 reports i686 by itself; another machine needs the shim.
    if (target_abi_ == TargetAbi::Ia32 && target_arch != "i686")
        machine_name_ = std::string(target_arch);
}

std::vector<std::string>
NamespaceJail::root_mount_arguments(const std::filesystem::path &rootfs) const
{
    if (overlay_mounts_.empty())
        return {"--bind", rootfs.string(), "/"};
    std::vector<std::string> args;
    for (const OverlayMount &mount : overlay_mounts_)
        args.insert(args.end(), {"--overlay-src", mount.lower.string(), "--overlay",
                                 mount.upper.string(), mount.work.string(), mount.destination});
    return args;
}

std::vector<std::string> NamespaceJail::namespace_arguments(core::ExecContext context) const
{
    std::vector<std::string> args;
    if (!live_system_)
    {
        args = {bubblewrap_program_path().string(),
                "--unshare-all",
                "--unshare-user",
                "--disable-userns",
                "--die-with-parent",
                "--new-session"};
        if (network_)
            args.insert(args.begin() + 2, "--share-net");
        return args;
    }
    if (context == core::ExecContext::HostCrossUser)
        throw std::runtime_error("Cross-toolchain (host) steps cannot run in live mode.");
    // The running system is changed by the real root user: no user
    // namespace, so chown/chgrp to any system account really happens.
    args = {bubblewrap_program_path().string(),
            "--unshare-ipc",
            "--unshare-pid",
            "--unshare-uts",
            "--unshare-cgroup-try",
            "--die-with-parent",
            "--new-session"};
    if (!network_)
        args.insert(args.begin() + 3, "--unshare-net");
    return args;
}

/// @brief One run_in_context() call: its bwrap arguments and the mount points it creates in
///        the rootfs.
///
/// @details The phases append the arguments in the order bwrap applies them: namespaces and
/// the root file system, the build tree, the chroot's own mounts and preload libraries, the
/// resolver, the environment, the working directory and user, and the command. The mount
/// points created for the run are members, so they are removed when the run ends, also when a
/// phase throws.
class NamespaceJail::SandboxRun
{
public:
    /// @brief Starts a run with the normalized rootfs path, without a trailing separator.
    /// @param jail Sandbox whose settings the run uses; its peak memory is recorded there.
    /// @param context Execution context of the run.
    /// @throws std::bad_alloc If the path cannot be built.
    SandboxRun(const NamespaceJail &jail, core::ExecContext context)
        : jail_(jail)
        , context_(context)
        , rootfs_(std::filesystem::absolute(jail.rootfs_dir_).lexically_normal())
        , chroot_(context != core::ExecContext::HostCrossUser)
    {
        while (rootfs_ != rootfs_.root_path() && rootfs_.filename().empty())
        {
            rootfs_ = rootfs_.parent_path();
        }
    }

    /// @brief Prepares the ownership log and finds the preload libraries of the run.
    ///
    /// @details Rootless ChrootRoot steps with an ownership map load the recorder, and chroot
    /// steps of a plan for another 32-bit machine than i686 the machine name shim; neither is
    /// loaded into a chroot without a dynamic loader.
    /// @throws std::runtime_error If the ownership log cannot be prepared.
    void find_preload_libraries()
    {
        const bool records_ownership = context_ == core::ExecContext::ChrootRoot &&
                                       !jail_.live_system_ && !jail_.ownership_log_path_.empty();
        const bool renames_machine = chroot_ && !jail_.live_system_ && !jail_.machine_name_.empty();
        if (records_ownership)
            ownership_log_ = prepare_ownership_log(jail_.ownership_log_path_);
        if ((records_ownership || renames_machine) && supports_dynamic_preload(rootfs_))
        {
            if (records_ownership)
                preload_.ownership = cached_chown_shim(jail_.target_abi_);
            if (renames_machine)
                preload_.machine_name = cached_machine_name_shim();
        }
    }

    /// @brief Starts the arguments with the namespace options and the root file system.
    ///
    /// @details HostCrossUser mounts the host read-only with private /proc, /dev, /tmp,
    /// /dev/shm, and an empty /run, then binds an external working directory and the rootfs.
    /// Chroot contexts mount the rootfs (or its overlays) as / with a read-only /sys and bind
    /// the sources directory at /sources when it is elsewhere or overlays capture the rootfs.
    /// @param workdir Working directory inside the sandbox; empty for none.
    /// @throws std::runtime_error For a host-cross context on a live system.
    /// @throws std::filesystem::filesystem_error If a mount point cannot be created.
    void add_root_mounts(const std::filesystem::path &workdir)
    {
        args_ = jail_.namespace_arguments(context_);
        if (context_ == core::ExecContext::HostCrossUser)
        {
            args_.insert(args_.end(), {"--ro-bind", "/", "/"});
            // The host's /run holds the session bus (and through it the systemd
            // user manager), the gpg and ssh agents, and container engines. A
            // socket on a read-only mount still accepts connections, so /run is
            // empty; a rootfs or working directory below it is bound again below.
            args_.insert(args_.end(), {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp",
                                       "--tmpfs", "/dev/shm", "--tmpfs", "/run"});
            if (!workdir.empty())
            {
                host_workdir_ = std::filesystem::absolute(workdir).lexically_normal();
                const std::filesystem::path relative_workdir =
                    host_workdir_.lexically_relative(rootfs_);
                const bool workdir_inside_rootfs =
                    !relative_workdir.empty() && *relative_workdir.begin() != "..";
                if (!workdir_inside_rootfs)
                    args_.insert(args_.end(),
                                 {"--bind", host_workdir_.string(), host_workdir_.string()});
            }
            args_.insert(args_.end(), {"--bind", rootfs_.string(), rootfs_.string()});
        }
        else
        {
            std::filesystem::create_directories(rootfs_ / "proc");
            std::filesystem::create_directories(rootfs_ / "dev" / "shm");
            std::filesystem::create_directories(rootfs_ / "tmp");
            std::filesystem::create_directories(rootfs_ / "run");
            if (std::filesystem::exists("/sys"))
                std::filesystem::create_directories(rootfs_ / "sys");

            const std::vector<std::string> root_mount = jail_.root_mount_arguments(rootfs_);
            args_.insert(args_.end(), root_mount.begin(), root_mount.end());
            if (std::filesystem::exists("/sys"))
                args_.insert(args_.end(), {"--ro-bind", "/sys", "/sys"});
            // Build steps always see their sources at /sources; with overlays
            // the build trees must bypass the capture, so bind them directly.
            if (!jail_.sources_dir_.empty())
            {
                const std::filesystem::path sources =
                    std::filesystem::absolute(jail_.sources_dir_).lexically_normal();
                if (!jail_.overlay_mounts_.empty() ||
                    sources != (rootfs_ / "sources").lexically_normal())
                {
                    std::filesystem::create_directories(sources);
                    args_.insert(args_.end(), {"--bind", sources.string(), "/sources"});
                }
            }
        }
    }

    /// @brief Binds the package's build tree kept outside the sources directory at its place there.
    /// @throws std::filesystem::filesystem_error If the mount point cannot be created.
    void add_build_tree_mount()
    {
        if (!jail_.build_tree_mount_.empty() && !jail_.sources_dir_.empty())
        {
            const std::filesystem::path sources =
                std::filesystem::absolute(jail_.sources_dir_).lexically_normal();
            const std::filesystem::path name = jail_.build_tree_mount_.filename();
            std::filesystem::create_directories(sources / name);
            const std::filesystem::path destination =
                context_ == core::ExecContext::HostCrossUser
                    ? sources / name
                    : std::filesystem::path("/sources") / name;
            args_.insert(args_.end(),
                         {"--bind", jail_.build_tree_mount_.string(), destination.string()});
        }
    }

    /// @brief Mounts a chroot's /proc, /dev, and temporary file systems and binds its preload
    ///        libraries and ownership log.
    /// @throws std::bad_alloc If the arguments cannot be built.
    void add_chroot_mounts()
    {
        if (chroot_)
        {
            args_.insert(args_.end(), {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp",
                                       "--tmpfs", "/run", "--tmpfs", "/dev/shm"});
            if (preload_.ownership)
            {
                preload_paths_.push_back(ownership_shim_destination(rootfs_, shim_mount_point_));
                args_.insert(args_.end(),
                             {"--ro-bind", preload_.ownership->string(), preload_paths_.back()});
            }
            if (preload_.machine_name)
            {
                preload_paths_.push_back(
                    machine_name_shim_destination(rootfs_, machine_shim_mount_point_));
                args_.insert(args_.end(),
                             {"--ro-bind", preload_.machine_name->string(), preload_paths_.back()});
            }
            if (ownership_log_)
            {
                // Below /run, not /tmp: book commands empty /tmp (LFS's Cleaning Up page runs
                // rm -rf /tmp/{*,.*}), and a mount point there cannot be removed.
                args_.insert(args_.end(),
                             {"--bind", ownership_log_->string(), "/run/.alfs-ownership.tsv"});
            }
        }
    }

    /// @brief Gives a networked chroot run the host's DNS settings (see resolver_bind()).
    /// @throws std::runtime_error If the resolver mount point cannot be created.
    void add_resolver_mount()
    {
        if (jail_.network_ && !jail_.live_system_ && context_ != core::ExecContext::HostCrossUser)
        {
            ResolverBind resolver = resolver_bind(rootfs_);
            if (resolver.created)
                resolver_mount_point_.emplace(*resolver.created);
            args_.insert(args_.end(), resolver.args.begin(), resolver.args.end());
        }
    }

    /// @brief Replaces the environment with the context's base variables and @p env.
    ///
    /// @details The preload libraries are prepended to `LD_PRELOAD`, the recorder and the
    /// machine name shim get their variables, and `LFS` loses its trailing separators.
    /// @param env Environment variables for the commands.
    /// @throws std::bad_alloc If the arguments cannot be built.
    void add_environment(const std::map<std::string, std::string> &env)
    {
        args_.insert(args_.end(), {"--clearenv"});
        if (context_ == core::ExecContext::HostCrossUser)
        {
            args_.insert(args_.end(), {"--setenv", "PATH", "/usr/bin:/usr/sbin:/bin:/sbin"});
            args_.insert(args_.end(), {"--setenv", "HOME", "/root"});
            args_.insert(args_.end(), {"--setenv", "LFS", rootfs_.string()});
        }
        else
        {
            args_.insert(args_.end(),
                         {"--setenv", "PATH",
                          "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                          "--setenv", "HOME", "/root", "--setenv", "TERM", "xterm-256color",
                          "--setenv", "PS1", R"((lfs chroot) \u:\w\$ )"});
        }
        std::map<std::string, std::string> sandbox_env = env;
        prepend_preload(sandbox_env, preload_paths_);
        if (ownership_log_)
            sandbox_env["ALFS_OWNERSHIP_LOG"] = "/run/.alfs-ownership.tsv";
        if (preload_.machine_name)
            sandbox_env["ALFS_UNAME_MACHINE"] = jail_.machine_name_;
        for (const auto &[key, value] : sandbox_env)
        {
            std::string environment_value = value;
            if (key == "LFS")
            {
                while (environment_value.size() > 1 && environment_value.back() == '/')
                {
                    environment_value.pop_back();
                }
            }
            args_.insert(args_.end(), {"--setenv", key, environment_value});
        }
    }

    /// @brief Sets the working directory and the user and capabilities of the commands.
    /// @param workdir Working directory inside the sandbox; empty for none.
    /// @throws std::bad_alloc If the arguments cannot be built.
    void add_workdir_and_user(const std::filesystem::path &workdir)
    {
        if (!workdir.empty())
            args_.insert(args_.end(), {"--chdir", context_ == core::ExecContext::HostCrossUser
                                                      ? host_workdir_.string()
                                                      : workdir.string()});
        // Live mode has no user namespace, so --uid/--gid are unavailable:
        // root steps already run as root, unprivileged ones drop privileges.
        // Root of a rootless chroot also bypasses file permissions like real root
        // (`groupadd` rewrites the 0400 /etc/gshadow). Only the caller's own UID
        // is mapped, so this grants nothing beyond the caller's own files.
        if (!jail_.live_system_ && context_ == core::ExecContext::ChrootRoot)
            args_.insert(args_.end(),
                         {"--uid", "0", "--gid", "0", "--cap-add", "CAP_DAC_OVERRIDE", "--cap-add",
                          "CAP_DAC_READ_SEARCH", "--cap-add", "CAP_FOWNER"});
        else if (!jail_.live_system_ && context_ == core::ExecContext::ChrootUnprivileged)
            args_.insert(args_.end(), {"--uid", "65534", "--gid", "65534"});
    }

    /// @brief Ends the arguments with the bash command line running @p script.
    ///
    /// @details The script runs under `set -e`; chroot steps first define the profile PATH
    /// helpers and source the readable `/etc/profile.d` scripts, host-cross steps run the
    /// environment preamble. A live unprivileged step drops to UID/GID 65534 with setpriv.
    /// @param script Commands to execute with bash.
    /// @param env_preamble Optional host-cross environment setup.
    /// @throws std::bad_alloc If the command cannot be built.
    void add_command(const std::string &script, const std::string &env_preamble)
    {
        std::string command = "set -e\n";
        if (context_ == core::ExecContext::ChrootRoot ||
            context_ == core::ExecContext::ChrootUnprivileged)
        {
            command += std::string(kProfilePathFunctions);
            command += "if [ -d /etc/profile.d ]; then\n"
                       "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                       "    if [ -r \"$_alfs_profile\" ]; then\n"
                       "      . \"$_alfs_profile\" || true\n"
                       "    fi\n"
                       "  done\n"
                       "  unset _alfs_profile\n"
                       "fi\n"
                       // Builds run in the C locale; i18n.sh is for login shells.
                       "unset LANG LANGUAGE ${!LC_@}\n"
                       "set -e\n";
        }
        if (context_ == core::ExecContext::HostCrossUser && !env_preamble.empty())
            command += "export LFS\n" + env_preamble + "\n";
        command += script;
        args_.emplace_back("--");
        if (jail_.live_system_ && context_ == core::ExecContext::ChrootUnprivileged)
            args_.insert(args_.end(),
                         {"setpriv", "--reuid=65534", "--regid=65534", "--clear-groups"});
        args_.insert(args_.end(), {"/bin/bash", "--noprofile", "--norc", "-c", std::move(command)});
    }

    /// @brief Runs the finished arguments (see detail::run_sandbox()) and records the peak memory.
    ///
    /// @details A networked run gets its abstract socket scope right before the fork.
    /// @param log_file Optional file receiving combined command output.
    /// @param verbose Whether command output is also streamed to the terminal.
    /// @return Process exit status, or -1 if the process did not exit normally.
    /// @throws std::runtime_error If the log cannot be opened, or process creation, output
    ///         capture, or waiting fails.
    int execute(const std::filesystem::path &log_file, bool verbose)
    {
        // A 32-bit x86 plan's chroot steps see the machine of a 32-bit system.
        const detail::SandboxPersonality persona = chroot_ && jail_.target_abi_ == TargetAbi::Ia32
                                                       ? detail::SandboxPersonality::Linux32
                                                       : detail::SandboxPersonality::Native;
        return detail::run_sandbox(args_, log_file, verbose, persona, jail_.network_,
                                   jail_.last_peak_rss_kb_);
    }

private:
    /// @brief Sandbox whose settings the run uses.
    const NamespaceJail &jail_;
    /// @brief Execution context of the run.
    core::ExecContext context_;
    /// @brief Normalized rootfs path without a trailing separator.
    std::filesystem::path rootfs_;
    /// @brief Whether the context is a chroot one.
    bool chroot_ = false;
    /// @brief Prepared host ownership log, bound for the recorder.
    std::optional<std::filesystem::path> ownership_log_;
    /// @brief Host paths of the preload libraries.
    PreloadLibraries preload_;
    /// @brief bwrap argument vector, program name first.
    std::vector<std::string> args_;
    /// @brief Absolute host path of a host-cross working directory.
    std::filesystem::path host_workdir_;
    /// @brief In-chroot paths of the preload libraries, in preload order.
    std::vector<std::string> preload_paths_;
    /// @brief Mount point of the ownership recorder, removed after the run.
    std::optional<ScopedMountPoint> shim_mount_point_;
    /// @brief Mount point of the machine name shim, removed after the run.
    std::optional<ScopedMountPoint> machine_shim_mount_point_;
    /// @brief Mount point of the resolver file, removed after the run.
    std::optional<ScopedMountPoint> resolver_mount_point_;
};

/// @brief Executes commands inside a Bubblewrap namespace and captures their output.
///
/// HostCrossUser mode provides writable temporary filesystems at /tmp and
/// /dev/shm and an empty /run, which hides the sockets the host keeps there, while
/// preserving writable rootfs and external work directories.
/// ChrootRoot mode optionally preloads the prebuilt ownership recorder for rootless
/// user namespaces. The exported LFS path is normalized without a trailing separator.
/// The sandbox reads standard input from /dev/null, so commands that prompt get EOF.
/// Chroot steps of a 32-bit x86 plan (set_target_arch()) run with `PER_LINUX32`, load
/// the 32-bit recorder, and for another machine than `i686` the machine name shim.
/// A networked run (set_network()) is kept off the host's abstract UNIX sockets
/// where the kernel can do it (detail::abstract_socket_scope()).
///
/// @param context Host-cross-user or chroot execution context.
/// @param script Commands to execute with bash.
/// @param env Environment variables for the commands.
/// @param workdir Working directory inside the sandbox.
/// @param env_preamble Optional host-cross environment setup.
/// @param log_file Optional file receiving combined command output.
/// @param verbose Whether command output is also streamed to the terminal.
/// @return Process exit status, or -1 if the process did not exit normally.
/// @throws std::runtime_error If process creation, output capture, or waiting fails.
int NamespaceJail::run_in_context(core::ExecContext context, const std::string &script,
                                  const std::map<std::string, std::string> &env,
                                  const std::filesystem::path &workdir,
                                  const std::string &env_preamble,
                                  const std::filesystem::path &log_file, bool verbose) const
{
    SandboxRun run(*this, context);
    run.find_preload_libraries();
    run.add_root_mounts(workdir);
    run.add_build_tree_mount();
    run.add_chroot_mounts();
    run.add_resolver_mount();
    run.add_environment(env);
    run.add_workdir_and_user(workdir);
    run.add_command(script, env_preamble);
    return run.execute(log_file, verbose);
}
} // namespace alfs::runner
