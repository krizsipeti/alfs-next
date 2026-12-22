# Installation: requirements, source, build, and test

[Back to the README](../README.md)

## Requirements

Building alfs-next needs Linux, a C17 and C++20 compiler with C++20
`std::format`: GCC 13 or newer, or Clang 17 or newer with libstdc++ 13 or
libc++ 17. CMake checks this when it configures and stops with a clear message
for an older compiler or standard library. CI tests GCC 15 and 16 and Clang 21
and fails on any warning there; older compilers within the minimums build
alfs-next but may warn. The other requirements are
CMake 3.20 or newer, and the OpenSSL (libcrypto), libcurl, and libxcrypt
(`crypt.h`, `libcrypt`; the menu hashes passwords with it) development files. FTXUI, pugixml, nlohmann/json, toml++, and CLI11 are bundled in
`third_party/`, and so are libarchive 3.8.11, zlib 1.4, bzip2 1.0.8,
xz/liblzma 5.8.5, and zstd 1.6.0: CMake builds them as static libraries (the first build takes a
minute longer) and links them into `alfs-builder`. Unpacking sources and
writing the rootfs archive, binary packages, and the initramfs all happen
in-process, so the host needs no `tar`, `xz`, `gzip`, `bzip2`, or `zstd`
program for alfs-next itself. `-DALFS_BUNDLED_ARCHIVE=OFF` uses the system
libarchive instead (it must have built-in gzip, bzip2, xz, and zstd support;
`doctor` checks that).
All downloads (builds, `prefetch`, kernel firmware) go through the linked
libcurl, and the rootless ownership recorder (`libalfs_chown_shim.so`, an
`LD_PRELOAD` library that records `chown` calls of staged chroot steps) is
built together with `alfs-builder`, so neither the `curl` program nor a C
compiler is needed at run time. Inside the sandbox the recorder is preloaded
from `/usr/lib/.alfs-chown-shim.so`, bound on an empty file that exists only
while a step runs: host AppArmor profiles attach by path, so Ubuntu's
profiles for `locale` and `hostname` also confine the target's programs of
that name, and they may load libraries from `/usr/lib` but not from `/tmp`
(where the recorder was before, which logged `ld.so: object ... cannot be
preloaded` for every such call).

Building 32-bit x86 systems (`target_arch` `i686` or `i586`, see
[CPU presets](cpu-presets.md#32-bit-systems)) also needs a C compiler that
links 32-bit programs, because the recorder must be loaded into 32-bit
programs too: `gcc-multilib` on Debian and Ubuntu (`gcc-16-multilib` for
GCC 16), `glibc-devel.i686` and `libgcc.i686` on Fedora, `lib32-glibc` and
`lib32-gcc-libs` from Arch Linux's multilib repository. CMake then builds the
32-bit recorder and the i586 machine name shim (`libalfs_uname_shim.so`)
into `lib32/`; without such a compiler it says so, alfs-next still builds,
and `build` and `add` refuse 32-bit plans. The IA32 emulation test program
(`alfs-ia32-probe`, a static program without the C library) needs no 32-bit
libraries, so an x86_64 build always has it.

At run time alfs-next uses these host programs; `alfs-builder doctor` checks
them, their versions, and the kernel features (`--all` for every feature,
`--feature image` etc. for one, `--live` for live mode, `--no-probe` to skip
the test sandboxes). `build` and `add` run the core checks automatically
before they change anything, and the `ia32` checks for a 32-bit plan
(`--skip-tool-check` skips them).

`doctor` also reports the hardware a build gets: the processors it may use
(affinity mask and cgroup `cpu.max` quota), the memory (`MemAvailable`, a
cgroup `memory.max` limit, swap and zram), and for each `--path` directory
(default `/mnt/lfs`, plus `/dev/shm`) the device kind (RAM, SSD, HDD, USB,
network), file system, and free space. It warns about a file system without
Unix owners and permissions (vfat, exFAT, NTFS), a read-only mount, and
`noexec`:

```sh
./build/alfs-builder doctor --path /mnt/lfs --path /var/cache/alfs
```

With `--benchmark` it also measures how fast each of these directories takes
the writes of a build (32 MiB flushed to the device, then 256 small files), so
a slow USB stick or an old disk stands out before a build tree is placed on it:

```text
Storage speed (build writes):
  /mnt/lfs: 24 MiB/s, 310 files/s (2.15 s)
  /dev/shm: 1992 MiB/s, 74448 files/s (0.02 s)
```

| Feature | Program | Minimum | Why |
| --- | --- | --- | --- |
| core | Linux kernel | 4.9 | rootless sandbox (`bwrap --disable-userns`); unprivileged user namespaces must be allowed |
| core | `bwrap` (Bubblewrap) | bundled 0.13.1, or 0.8.0 | build sandbox; alfs-next builds its own (see below), a system `bwrap` is used only with `-DALFS_BUNDLED_BWRAP=OFF` or `ALFS_BWRAP` |
| core | libarchive (linked) | gzip, bzip2, xz, zstd built in | reported by `doctor` as "Archive library" |
| core | `bash` | 3.2 | the book's host-requirement script, host-side build steps |
| core (recommended) | `libalfs_chown_shim.so` | built with alfs-next | rootless ownership recorder, found next to `alfs-builder`, in `../libexec/alfs-next/`, or via `ALFS_CHOWN_SHIM`; without it staged files are owned by root |
| core (recommended) | Linux kernel (Landlock) | 6.12 (Landlock ABI 6) | keeps the steps of packages that need the network off the host's abstract UNIX sockets; only `doctor` reports it ("Landlock ABI"), and without it a build warns when its first such package starts |
| overlay (recommended) | Linux kernel | 5.11 | overlay mounts in user namespaces |
| overlay (recommended) | `bwrap` | 0.10.0 | `--overlay` for precise file tracking (snapshots otherwise); the bundled one has it |
| fetch | `git` | 2.23 | cloning and updating the books |
| image | `mkfs.ext4`, `debugfs` (e2fsprogs) | 1.43 | root filesystem (`mkfs.ext4 -d`) and its ownership |
| image (recommended) | `grub-mkstandalone`, `grub-mkimage` (with the i386-pc `boot.img`) | 2.02 | EFI loader when the rootfs brings none; BIOS core image |
| image (recommended) | `qemu-img` | any | qcow2 output |
| live | `setpriv` (util-linux) | 2.24 | unprivileged steps on the running system |
| ia32 | Linux kernel | IA32 emulation | chroot steps of an `i686` or `i586` plan run as 32-bit programs (`CONFIG_IA32_EMULATION`, not turned off with the boot parameter `ia32_emulation=0`); checked by running `alfs-ia32-probe` (`libexec/alfs-next/`, or `ALFS_IA32_PROBE`) |
| ia32 | `lib32/libalfs_chown_shim.so` | built with alfs-next by a C compiler that links 32-bit programs | the ownership recorder of 32-bit programs, found in `lib32/` next to `alfs-builder`, in `../libexec/alfs-next/lib32/`, or via `ALFS_CHOWN_SHIM32` |
| ia32 | `lib32/libalfs_uname_shim.so` | built like the 32-bit recorder | makes `uname()` report `i586` in the chroot steps of an `i586` plan; found like the 32-bit recorder, or via `ALFS_UNAME_SHIM32` |

The LFS/MLFS host requirements of the books themselves (compiler, binutils,
coreutils, `tar` and `xz` for the cross-toolchain chapters, and so on, and the
book's own minimum kernel) are a separate check:
`alfs-builder check --book lfs` runs the book's `version-check.sh`, and `build`
runs it before the first package. Both run it in a Bubblewrap sandbox that sees
the host read-only and has no network, so `check` needs the same unprivileged
user namespaces as a build.

Bubblewrap runs build commands in isolated mount, user, PID, IPC, UTS, and network
namespaces. Host filesystems are read-only in host-cross-toolchain steps; only
the selected target root filesystem is writable. Build commands run with
umask 022, as the books set it for the `lfs` user, whatever the caller's
umask is: a host login umask of 002 (Ubuntu, Fedora) would otherwise leave
`/etc/passwd`, programs in `/usr/bin`, and `/boot` group-writable. Files
alfs-next itself writes into the target during a build get the same umask.
A rootfs built before this change can be checked with
`find <rootfs> -xdev -perm -g+w ! -perm -o+w ! -type l`.

Host-cross-toolchain steps start from an empty environment, like the `lfs`
user's `.bash_profile` (`exec env -i`), and run the book's `.bashrc` of
section 4.4 before their commands: `set +h`, `umask 022`, `LC_ALL=POSIX`, the
target triples, and the book's `PATH` (`$LFS/tools/bin:/usr/bin`, with `/bin`
only where it is not a symbolic link). `LFS` is the real rootfs path instead
of `/mnt/lfs`, and `MAKEFLAGS` comes from `--jobs` instead of the appended
`export MAKEFLAGS` line. MLFS sets `CONFIG_SITE` but leaves it out of its
`export` line, so alfs-next exports it, as LFS does: unexported, `configure`
would still read a host `/usr/share/config.site` (Fedora, openSUSE). A change
to this environment changes the hash of every host-cross-toolchain package,
so after the plan is generated again `build --resume` rebuilds them and,
unless `--no-cascade` is given, everything that depends on them.

Network access is disabled
inside build steps, so sources must be available in the target `sources`
directory before each package enters the sandbox. The exception are the
packages whose book page says an Internet connection is needed for building
(BLFS `&build-use-internet;`: rust, cargo-c, cbindgen, rust-bindgen, librsvg,
glycin, wayfire, and others that download a bootstrap compiler or Rust crates
while building): their steps share the host's network (`--share-net`), and
chroot steps read the host's `/etc/resolv.conf` for DNS, bound into the
sandbox without being written to the target. On Linux 6.12 and newer,
Landlock keeps these steps off the host's abstract UNIX sockets (an X
server's, for example), which belong to the shared network namespace; an
older kernel lets them connect, and the build warns about it (see
[SECURITY.md](../SECURITY.md)). The build prints `[NET]` for
such a package; `build --offline` (and `add --offline`) refuse a plan that
contains one instead of granting it the network. Pages that need the Internet
only for tests stay offline. The executor fetches and
checksum-verifies each package's sources just in time — with `--offline`, a
source or firmware blob that is missing locally fails the build instead of
being fetched; unchanged packages skipped by `--resume` do not restore or
fetch their artifacts. This is stronger
containment than `chroot`, but it is not equivalent to a virtual machine and
cannot protect against kernel vulnerabilities.

## Get the source

Clone the project and initialize its vendored dependency submodules:

```sh
git clone --recurse-submodules https://github.com/krizsipeti/alfs-next.git
cd alfs-next
```

If you already cloned without submodules:

```sh
git submodule update --init --recursive
```

The archive libraries are pinned submodules under `third_party/`:
`libarchive` (v3.8.11), `zlib` (v1.4), `bzip2` (bzip2-1.0.8, from
sourceware.org; it ships only a Makefile, so `cmake/bzip2/CMakeLists.txt`
builds its library), `xz` (v5.8.5), and `zstd` (v1.6.0).
Every submodule is pinned to an upstream release tag. Each Monday the
`submodule-releases` workflow looks for newer release tags and opens one pull
request per new release, which moves the submodule to the tag and updates the
versions on this page; check the release notes for build changes before
merging it. `.github/scripts/submodule-releases.py` without options lists the
pinned and the newest releases locally.

Bubblewrap is a pinned submodule too: `third_party/bubblewrap` (v0.13.1,
https://github.com/containers/bubblewrap). `cmake/Bubblewrap.cmake` builds it
as `libexec/alfs-next/bwrap`, so every installation has a Bubblewrap with
`--disable-userns` and `--overlay` (precise file tracking) whatever the
distribution ships. It is built without SELinux, and a small
`<sys/capability.h>` with `cap_from_name()` (`cmake/bubblewrap/`) replaces the
libcap development package. The bundled copy runs only unprivileged, in user
namespaces: it is never installed set-user-ID, and a set-user-ID copy is
ignored. `-DALFS_BUNDLED_BWRAP=OFF` uses the `bwrap` on `PATH` instead, and
the `ALFS_BWRAP` environment variable forces a specific program. Unprivileged
user namespaces must still be allowed by the kernel: on systems that restrict
them with AppArmor (Ubuntu 23.10 and newer), the bundled `bwrap` needs an
AppArmor profile that allows `userns`, because the distribution's profile
covers only `/usr/bin/bwrap`; `alfs-builder doctor` reports this.

With `-DALFS_BUNDLED_BWRAP=OFF` on Ubuntu, the system `/usr/bin/bwrap` is
confined by the `bwrap-userns-restrict` AppArmor profile, which runs the
sandbox under `unpriv_bwrap` and denies it every capability. User namespaces
still work, but the root steps of a staged build fail on files only root may
write (`/etc/gshadow: Permission denied`). `alfs-builder doctor` checks this
("Sandbox root steps"). Keep the bundled `bwrap`, or unload that profile
(`sudo apparmor_parser -R /etc/apparmor.d/bwrap-userns-restrict`) and allow
unprivileged user namespaces another way, as CI does.

## Build and test

```sh
cmake -S . -B build
cmake --build build --parallel "$(nproc)"
ctest --test-dir build --output-on-failure
```

Without an explicit `-DCMAKE_BUILD_TYPE`, an optimized `RelWithDebInfo` build
is configured, because unoptimized builds parse the books several times slower.
`alfs-builder --version` prints the `project()` version of `CMakeLists.txt`
followed by `git describe --always --dirty` of the checkout it was built from
(`0.1.0 (b419849-dirty)`); without Git, outside a checkout, or with
`-DALFS_VERSION_FROM_GIT=OFF` it is the bare project version. The text is
regenerated on every build into a single source file, so a new commit
recompiles only that file. Programs run from the build directory (and the
tests) read the shipped `rules/` from the source tree when the working
directory has none; an installed `alfs-builder` uses only the installed copy.
`-DALFS_SOURCE_TREE_RULES=OFF` turns that fallback off and keeps the source
and build paths out of the binaries.
GitHub Actions (`.github/workflows/ci.yml`) runs the same steps on every push to
`main` and every pull request on Ubuntu 26.04: GCC 15 RelWithDebInfo, GCC 15
Debug with AddressSanitizer and UndefinedBehaviorSanitizer, GCC 16
RelWithDebInfo, and Clang 21 RelWithDebInfo, with unprivileged user namespaces
allowed for the sandbox tests. A warning in `src/`, `include/`, `tests/`, or
`cmake/bubblewrap/cap_from_name.c` fails the run, and so do a file that `clang-format` 21 would change and a
clang-tidy finding in a changed source or a source that reads a changed
header: every check of `.clang-tidy` is enforced except
`readability-function-size`, which is advisory; every source is checked
weekly. The workflows themselves are linted with actionlint and
zizmor, and `.github/scripts/check-agent-rules.py` checks that every coding
agent (GitHub Copilot, Claude Code, and those that read `AGENTS.md`) reads the
same project rules. Run the same clang-tidy checks locally with
`.github/scripts/clang-tidy.sh <build-dir> [<base-ref>]` on a build configured
with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`.
The CLI executable is `build/alfs-builder`, with the ownership recorder
`build/libalfs_chown_shim.so`, the 32-bit preload libraries in `build/lib32/`
(when the C compiler links 32-bit programs), the bundled
`build/libexec/alfs-next/bwrap`, and `build/libexec/alfs-next/alfs-ia32-probe`
next to it.
`cmake --install build` installs `bin/alfs-builder`,
`libexec/alfs-next/libalfs_chown_shim.so`, `libexec/alfs-next/bwrap`,
`libexec/alfs-next/alfs-ia32-probe`, the 32-bit
`libexec/alfs-next/lib32/libalfs_chown_shim.so` and `libalfs_uname_shim.so`
(when built), the rule files as `share/alfs-next/rules/*.toml`, and
`LICENSE`, `README.md`,
`SECURITY.md`, `CONTRIBUTING.md`, and these `docs/*.md` pages in
`share/doc/alfs-next/` under the install prefix (`--prefix`
or `CMAKE_INSTALL_PREFIX`); keep them together when copying the program
elsewhere. Display available commands and options
with:

```sh
./build/alfs-builder --help
```
