#pragma once
#include "alfs/core/ExecContext.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::runner
{
/// @brief The PATH helpers of the BLFS `/etc/profile` (`pathremove`,
///        `pathprepend`, `pathappend`), exported to child shells.
///
/// @details BLFS `profile.d` scripts call them (rustc.sh adds `/opt/rustc/bin`
/// with `pathprepend`). The book's Bash Shell Startup Files page defines them
/// in `/etc/profile`, but chroot steps source only `/etc/profile.d`, so the
/// steps define them first.
inline constexpr std::string_view kProfilePathFunctions =
    "pathremove () {\n"
    "        local IFS=':'\n"
    "        local NEWPATH\n"
    "        local DIR\n"
    "        local PATHVARIABLE=${2:-PATH}\n"
    "        for DIR in ${!PATHVARIABLE} ; do\n"
    "                if [ \"$DIR\" != \"$1\" ] ; then\n"
    "                  NEWPATH=${NEWPATH:+$NEWPATH:}$DIR\n"
    "                fi\n"
    "        done\n"
    "        export $PATHVARIABLE=\"$NEWPATH\"\n"
    "}\n"
    "pathprepend () {\n"
    "        pathremove $1 $2\n"
    "        local PATHVARIABLE=${2:-PATH}\n"
    "        export $PATHVARIABLE=\"$1${!PATHVARIABLE:+:${!PATHVARIABLE}}\"\n"
    "}\n"
    "pathappend () {\n"
    "        pathremove $1 $2\n"
    "        local PATHVARIABLE=${2:-PATH}\n"
    "        export $PATHVARIABLE=\"${!PATHVARIABLE:+${!PATHVARIABLE}:}$1\"\n"
    "}\n"
    "export -f pathremove pathprepend pathappend\n";

/// @brief One overlay mount used to capture a package's writes.
///
/// @details The sandbox mounts @p lower read-only underneath @p upper at
/// @p destination; everything the package writes lands in @p upper.
struct OverlayMount
{
    std::filesystem::path lower;
    std::filesystem::path upper;
    std::filesystem::path work;
    std::string destination;
};

/// @brief File name of the prebuilt rootless ownership recorder (LD_PRELOAD library).
inline constexpr const char *kOwnershipRecorderName = "libalfs_chown_shim.so";

/// @brief File name of the prebuilt machine name shim of 32-bit chroot steps (LD_PRELOAD
///        library, only in kLib32Directory).
inline constexpr const char *kMachineNameShimName = "libalfs_uname_shim.so";

/// @brief Directory beside the native preload libraries that holds their 32-bit x86 builds.
inline constexpr const char *kLib32Directory = "lib32";

/// @brief File name of the 32-bit x86 test program in `libexec/alfs-next`.
inline constexpr const char *kIa32ProbeName = "alfs-ia32-probe";

/// @brief Instruction set of the programs a plan's chroot steps run, as alfs-builder sees it.
enum class TargetAbi : std::uint8_t
{
    /// @brief alfs-builder's own: the plan builds for the build host's architecture.
    Native,
    /// @brief 32-bit x86 (`i686`, `i586`) while alfs-builder is an x86_64 program: chroot
    ///        steps run with `personality(PER_LINUX32)` and load the 32-bit preload
    ///        libraries of kLib32Directory.
    Ia32,
};

/// @brief Tells which programs the chroot steps of a plan for an architecture run.
///
/// @param target_arch The plan's `target_arch`.
/// @return TargetAbi::Ia32 for `i386` to `i686` when alfs-builder is an x86_64 program,
///         otherwise TargetAbi::Native (a plan for another architecture than the host's
///         is refused by the host checks, not here).
/// @throws None.
[[nodiscard]] TargetAbi target_abi_for_arch(std::string_view target_arch);

/// @brief Finds the prebuilt ownership recorder library for the programs of a plan.
///
/// @details Looks at $ALFS_CHOWN_SHIM, next to the running executable, in
/// `../libexec/alfs-next/` and `../lib/alfs-next/` relative to it, at the
/// configured install location, and in the build tree. For TargetAbi::Ia32 it
/// looks at $ALFS_CHOWN_SHIM32 and in the kLib32Directory of each of those
/// directories instead, and takes only a 32-bit x86 ELF library: alfs-next
/// builds it only when its C compiler can link 32-bit programs (gcc-multilib).
///
/// @param abi Programs the library is loaded into.
/// @return Absolute library path, or an empty path when none exists.
/// @throws None.
[[nodiscard]] std::filesystem::path ownership_recorder_path(TargetAbi abi = TargetAbi::Native);

/// @brief Finds the prebuilt 32-bit machine name shim.
///
/// @details Chroot steps of an `i586` plan load it: under `PER_LINUX32`
/// `uname()` reports `i686`, and the shim replaces the machine name with
/// `$ALFS_UNAME_MACHINE`. Looks at $ALFS_UNAME_SHIM32 and in the
/// kLib32Directory of the directories ownership_recorder_path() searches;
/// only a 32-bit x86 ELF library is taken.
///
/// @return Absolute library path, or an empty path when none exists.
/// @throws None.
[[nodiscard]] std::filesystem::path machine_name_shim_path();

/// @brief Finds the 32-bit x86 test program built with alfs-next.
///
/// @details A static program without libc that only exits through the
/// 32-bit system call gate: it runs when the kernel runs 32-bit x86 programs
/// (IA32 emulation). Looks at $ALFS_IA32_PROBE, in `libexec/alfs-next/` next
/// to the running executable (build tree), in `../libexec/alfs-next/` and
/// `../lib/alfs-next/` relative to it, at the configured install location,
/// and in the build tree.
///
/// @return Absolute path of an executable file, or an empty path when none exists.
/// @throws None.
[[nodiscard]] std::filesystem::path ia32_probe_path();

/// @brief Finds the Bubblewrap built with alfs-next (libexec/alfs-next/bwrap).
///
/// @details Looks in `libexec/alfs-next/` next to the running executable
/// (build tree), in `../libexec/alfs-next/` and `../lib/alfs-next/`
/// relative to it, at the configured install location, and in the build
/// tree. Set-user-ID copies are ignored: the bundled Bubblewrap is only
/// meant for unprivileged user namespaces.
///
/// @return Absolute path, or an empty path when none is installed.
/// @throws None.
[[nodiscard]] std::filesystem::path bundled_bubblewrap_path();

/// @brief First Landlock ABI version that scopes abstract UNIX sockets
///        (`LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET`, Linux 6.12).
inline constexpr int kAbstractSocketScopeLandlockAbi = 6;

/// @brief Returns the Landlock ABI version of the running kernel.
///
/// @details From kAbstractSocketScopeLandlockAbi on, the sandbox keeps the steps of
/// a networked run (NamespaceJail::set_network()) off the abstract UNIX sockets of
/// the host's network namespace.
///
/// @return The version, or 0 when the kernel has no Landlock or it is turned off.
/// @throws None.
[[nodiscard]] int landlock_abi_version();

/// @brief Returns the Bubblewrap program the sandbox runs.
///
/// @details $ALFS_BWRAP wins (tests, or to force a system copy), then the
/// bundled Bubblewrap, then `bwrap` from @p search_path.
///
/// @param search_path Colon-separated PATH for the last fallback (empty:
///        the process PATH).
/// @return Program path, or "bwrap" when nothing was found (exec fails then).
/// @throws None.
[[nodiscard]] std::filesystem::path bubblewrap_program_path(std::string_view search_path = {});

/// @brief Whether a sandbox records the owners its rootless `ChrootRoot` commands set.
enum class OwnershipRecording
{
    /// Owners are not recorded (live targets, sandboxes whose owners do not matter).
    Off,
    /// The ownership recorder appends them to the rootfs's ownership map
    /// (`var/lib/alfs/ownership-map.tsv`, see OwnershipMap.hpp).
    Rootfs,
};

/// @brief Runs build commands inside isolated Bubblewrap namespaces.
class NamespaceJail
{
public:
    /// @brief Creates a sandbox for the target root filesystem.
    ///
    /// @param rootfs_dir Target filesystem writable by the build.
    /// @param ownership Whether rootless `ChrootRoot` commands record the owners they set
    ///        into the rootfs's ownership map, which each such run creates when missing.
    /// @param sources_dir Host sources directory; bound to /sources in chroot
    ///        contexts when it is not already `<rootfs>/sources`.
    /// @param live_system True when @p rootfs_dir is the running system: the
    ///        sandbox then runs with the caller's real root privileges (no
    ///        user namespace), so ownership changes are real.
    explicit NamespaceJail(std::filesystem::path rootfs_dir,
                           OwnershipRecording ownership = OwnershipRecording::Off,
                           std::filesystem::path sources_dir = {}, bool live_system = false);

    /// @brief Returns the Bubblewrap namespace options used for a context.
    ///
    /// @param context Execution context.
    /// @return Leading bwrap arguments (program name and isolation flags).
    /// @throws std::runtime_error For a host-cross context on a live system.
    [[nodiscard]] std::vector<std::string> namespace_arguments(core::ExecContext context) const;

    /// @brief Captures chroot writes in overlays instead of the rootfs.
    ///
    /// @param mounts Overlays ordered parents first (the root `/` first);
    ///        an empty list restores the plain writable rootfs bind.
    /// @throws None.
    void set_overlay_mounts(std::vector<OverlayMount> mounts);

    /// @brief Binds a package's tree built outside the sources directory at its place there.
    ///
    /// @details The tree (in RAM or on a fast disk) appears as
    /// `/sources/<name>` in chroot contexts and as `<sources>/<name>` in the
    /// host-cross context, so build commands see the usual path. The empty
    /// mount point is created in the sources directory by run_in_context(),
    /// which refuses a symbolic link in its place or on the way to it.
    ///
    /// @param host_tree Host path of the tree; empty removes the bind.
    /// @throws None.
    void set_build_tree_mount(std::filesystem::path host_tree)
    {
        build_tree_mount_ = std::move(host_tree);
    }

    /// @brief Keeps or removes network access for the following runs.
    ///
    /// @details For packages whose book says building needs the Internet.
    /// The sandbox then shares the host's network namespace, and chroot
    /// contexts get the host's `/etc/resolv.conf` for DNS without writing it
    /// to the rootfs: it is bound over the target's file, at the `/run` path
    /// a target symbolic link names, or on an empty mount point created for
    /// the run and removed afterwards. The network namespace also holds the
    /// host's abstract UNIX sockets (an X server's `@/tmp/.X11-unix/X0`),
    /// which an empty `/tmp` and `/run` do not hide: with Landlock ABI
    /// kAbstractSocketScopeLandlockAbi (landlock_abi_version()) the sandbox's
    /// programs connect only to abstract sockets created inside it; on an
    /// older kernel the first networked run prints a warning.
    ///
    /// @param enabled True to keep the network.
    /// @throws None.
    void set_network(bool enabled) { network_ = enabled; }

    /// @brief Tells whether runs keep network access.
    /// @return The value of @ref set_network.
    /// @throws None.
    [[nodiscard]] bool network() const { return network_; }

    /// @brief Sets the architecture of the plan whose steps the following runs execute.
    ///
    /// @details For a 32-bit x86 plan (`i686`, `i586`) on an x86_64 alfs-builder
    /// (target_abi_for_arch()), chroot steps run with `personality(PER_LINUX32)`,
    /// so `uname -m` reports `i686` as on a 32-bit system, and preload the 32-bit
    /// ownership recorder. A plan for another 32-bit machine than `i686` also
    /// preloads the machine name shim with `ALFS_UNAME_MACHINE` set to it, so
    /// `uname()` reports, for example, `i586`. Host-cross steps stay 64-bit
    /// programs of the build host.
    ///
    /// @param target_arch The plan's `target_arch`; empty or the host's for a native plan.
    /// @throws std::bad_alloc If the machine name cannot be copied.
    void set_target_arch(std::string_view target_arch);

    /// @brief Returns the instruction set of the programs chroot steps run.
    /// @return The ABI @ref set_target_arch chose; TargetAbi::Native before.
    /// @throws None.
    [[nodiscard]] TargetAbi target_abi() const { return target_abi_; }

    /// @brief Returns the machine name chroot steps get from the machine name shim.
    /// @return Such as `i586`; empty when they see the personality's own machine name.
    /// @throws None.
    [[nodiscard]] const std::string &machine_name() const { return machine_name_; }

    /// @brief Returns the Bubblewrap arguments that mount the chroot root.
    ///
    /// @param rootfs Normalized rootfs path.
    /// @return `--bind rootfs /`, or the overlay arguments when set.
    /// @throws None.
    [[nodiscard]] std::vector<std::string>
    root_mount_arguments(const std::filesystem::path &rootfs) const;

    /// @brief Runs a command sequence in a Bubblewrap-isolated execution context.
    ///
    /// Standard input is /dev/null, so a command that prompts or calls `read` gets
    /// EOF instead of blocking an unattended build; heredocs keep their own input.
    ///
    /// @param context Host-cross-user or chroot execution context.
    /// @param script Commands to execute with bash.
    /// @param env Environment variables for the commands.
    /// @param workdir Working directory inside the sandbox.
    /// @param env_preamble Optional host-cross environment setup.
    /// @param log_file Optional file receiving combined command output.
    /// @param verbose Whether command output is also streamed to the terminal.
    /// A recording ChrootRoot run also binds the rootfs's ownership map at
    /// `/run/.alfs-ownership.tsv` (prepare_ownership_map()).
    /// The mount points a run makes in the rootfs (`/proc`, `/dev/shm`, `/tmp`,
    /// `/run`, `/sys`, a sources directory inside it and a build tree's mount
    /// point, `/etc/resolv.conf`, the preload libraries in `/usr/lib`) are
    /// reached from the rootfs one name at a time without following a symbolic
    /// link, which a build step may have planted to lead them onto the host.
    /// The peak memory of the run is kept for @ref last_peak_rss_kb.
    /// @return Process exit status, or -1 if the process did not exit normally.
    /// @throws std::runtime_error If a symbolic link or another file is in place of a mount
    ///     point's directory, or of one leading to it, or if process creation, output capture,
    ///     or waiting fails.
    /// @throws std::filesystem::filesystem_error If the rootfs or a sources directory outside it
    ///     cannot be created.
    int run_in_context(core::ExecContext context, const std::string &script,
                       const std::map<std::string, std::string> &env,
                       const std::filesystem::path &workdir, const std::string &env_preamble = "",
                       const std::filesystem::path &log_file = {}, bool verbose = false) const;

    /// @brief Returns the peak resident set size of the last `run_in_context` call.
    ///
    /// @details Taken from `wait4` (`ru_maxrss`) of the process that starts
    /// bwrap as a child subreaper and reaps every descendant: it is the largest
    /// single process of the command tree, not the sum of processes that ran
    /// at the same time.
    ///
    /// @return Kibibytes, or 0 before the first run or when the kernel reported none.
    /// @throws None.
    [[nodiscard]] std::int64_t last_peak_rss_kb() const { return last_peak_rss_kb_; }

private:
    /// @brief One run_in_context() call, defined in NamespaceJail.cpp: its bwrap arguments
    ///        and the mount points it creates in the rootfs.
    class SandboxRun;

    std::filesystem::path rootfs_dir_;
    OwnershipRecording ownership_ = OwnershipRecording::Off;
    std::filesystem::path sources_dir_;
    bool live_system_ = false;
    std::vector<OverlayMount> overlay_mounts_;
    std::filesystem::path build_tree_mount_;
    bool network_ = false;
    /// @brief Programs of chroot steps (see @ref set_target_arch).
    TargetAbi target_abi_ = TargetAbi::Native;
    /// @brief Machine name the machine name shim reports; empty without the shim.
    std::string machine_name_;
    /// @brief Peak RSS of the last sandbox run, in KiB (see @ref last_peak_rss_kb).
    mutable std::int64_t last_peak_rss_kb_ = 0;
};
} // namespace alfs::runner
