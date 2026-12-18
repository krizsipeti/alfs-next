# alfs-next

[![CI](https://github.com/krizsipeti/alfs-next/actions/workflows/ci.yml/badge.svg)](https://github.com/krizsipeti/alfs-next/actions/workflows/ci.yml)

## Offline optional dependency handling

Chroot package build commands automatically use Meson's `--wrap-mode=nodownload` for `meson setup` and CMake's `-DFETCHCONTENT_FULLY_DISCONNECTED=ON` for configure invocations (every `cmake` call, `cmake --preset` included, except the `--build`, `--install`, `--open`, `--workflow`, `--find-package`, `--list-presets`, `--version`, `--help`, `-E`, and `-P` modes) unless the command already supplies the setting. Only commands the shell runs get the flags: text in comments, quotes, and here-document bodies, words that are not in command position (`which cmake`, `command -v cmake`), and a bare `cmake` without arguments stay as written. These defaults prevent configure steps from trying to fetch optional projects in the network-isolated build environment.

The BLFS make-ca page runs `make-ca -g`, which downloads Mozilla's CA list
(`certdata.txt`) during the build. alfs-next makes that file a source of the
make-ca package instead: the executor and `prefetch` download it once into the
source cache like any tarball (it has no published checksum), and the command
becomes `make-ca -C /sources/certdata.txt`. The `update-pki` timer installed
on the target still runs `make-ca -g` later, with network.

Cycle-breaker TOML entries accept `configure_target = "primary"` (the default) to apply configure flags only to the first command block that contains a configure invocation in a pass-1 recipe, or `configure_target = "all"` to apply them to every matching invocation. A rule only fires when the cycle is really active for the configured dependency classes (`before` references `target` and `target` references `before`); whenever a pass-1 node is scheduled, the complete package is scheduled too and rebuilt after the cycle partner. `rules/optional_flags.toml` records conditional optional-dependency fallbacks for BLFS packages (`[[rule]]`) and corrections of book errors (`[[require]]`: `package`, `dependency` as the book references it, and `reason`), which make a dependency the book lists as recommended, optional, or run-time only a required one before resolution, so it is scheduled and built first; for example libass needs HarfBuzz although the book lists it as optional, and docbook-xsl registers its stylesheets with libxml2's `xmlcatalog` although the book lists libxml2 only at run time (without the catalog entries `xsltproc --nonet` cannot find the stylesheets, and polkit's man pages fail). CMake flags are only injected into configure invocations, never into `cmake --build`, `cmake --install`, `cmake -E`, or `cmake -P`. A rule handles `./configure`, `meson setup`, and `cmake` of one command block independently, and only a tool it has flags for makes a block the primary configure command.


`alfs-next` is a C++20 command-line tool for selecting packages from the Linux
From Scratch (LFS), Multilib Linux From Scratch (MLFS), Beyond Linux From
Scratch (BLFS), Gaming Linux From Scratch (GLFS), and Supplemental Linux From
Scratch (SLFS) books, resolving their
dependencies into a build plan, and executing that plan.

## Requirements

Building alfs-next needs Linux, a C11 and C++20 compiler (tested with GCC 15 and 16 and Clang 21),
CMake 3.20 or newer, and the OpenSSL (libcrypto), libcurl, and libxcrypt
(`crypt.h`, `libcrypt`; the menu hashes passwords with it) development files. FTXUI, pugixml, nlohmann/json, toml++, and CLI11 are bundled in
`third_party/`, and so are libarchive 3.8.11, zlib 1.3.1, bzip2 1.0.8,
xz/liblzma 5.8.5, and zstd 1.5.7: CMake builds them as static libraries (the first build takes a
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

At run time alfs-next uses these host programs; `alfs-builder doctor` checks
them, their versions, and the kernel features (`--all` for every feature,
`--feature image` etc. for one, `--live` for live mode, `--no-probe` to skip
the test sandboxes). `build` and `add` run the core checks automatically
before they change anything (`--skip-tool-check` skips them).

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
| overlay (recommended) | Linux kernel | 5.11 | overlay mounts in user namespaces |
| overlay (recommended) | `bwrap` | 0.10.0 | `--overlay` for precise file tracking (snapshots otherwise); the bundled one has it |
| fetch | `git` | 2.23 | cloning and updating the books |
| image | `mkfs.ext4`, `debugfs` (e2fsprogs) | 1.43 | root filesystem (`mkfs.ext4 -d`) and its ownership |
| image (recommended) | `grub-mkstandalone`, `grub-mkimage` (with the i386-pc `boot.img`) | 2.02 | EFI loader when the rootfs brings none; BIOS core image |
| image (recommended) | `qemu-img` | any | qcow2 output |
| live | `setpriv` (util-linux) | 2.24 | unprivileged steps on the running system |

The LFS/MLFS host requirements of the books themselves (compiler, binutils,
coreutils, `tar` and `xz` for the cross-toolchain chapters, and so on, and the
book's own minimum kernel) are a separate check:
`alfs-builder check --book lfs` runs the book's `version-check.sh`, and `build`
runs it before the first package.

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
sandbox without being written to the target. The build prints `[NET]` for
such a package. Pages that need the Internet only for tests stay offline. The executor fetches and
checksum-verifies each package's sources just in time; unchanged packages
skipped by `--resume` do not restore or fetch their artifacts. This is stronger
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
`libarchive` (v3.8.11), `zlib` (v1.3.1), `bzip2` (bzip2-1.0.8, from
sourceware.org; it ships only a Makefile, so `cmake/bzip2/CMakeLists.txt`
builds its library), `xz` (v5.8.5), and `zstd` (v1.5.7).
When updating one, check its release notes and keep the versions in this
README and in `cmake/BundledArchive.cmake` in sync.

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

## Build and test

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Without an explicit `-DCMAKE_BUILD_TYPE`, an optimized `RelWithDebInfo` build
is configured, because unoptimized builds parse the books several times slower.
GitHub Actions (`.github/workflows/ci.yml`) runs the same steps on every push to
`main` and every pull request on Ubuntu 26.04: GCC 15 RelWithDebInfo, GCC 15
Debug with AddressSanitizer and UndefinedBehaviorSanitizer, GCC 16
RelWithDebInfo, and Clang 21 RelWithDebInfo, with unprivileged user namespaces
allowed for the sandbox tests. A warning in `src/`, `include/`, or `tests/`
fails the run, and so do a file that `clang-format` 21 would change and a
clang-tidy finding in a changed source: every check of `.clang-tidy` is
enforced except `readability-function-size`, which is advisory; every source
is checked weekly. Run the same clang-tidy checks locally with
`.github/scripts/clang-tidy.sh <build-dir> [<base-ref>]` on a build configured
with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`.
The CLI executable is `build/alfs-builder`, with the ownership recorder
`build/libalfs_chown_shim.so` and the bundled `build/libexec/alfs-next/bwrap`
next to it. `cmake --install build` installs `bin/alfs-builder`,
`libexec/alfs-next/libalfs_chown_shim.so`, `libexec/alfs-next/bwrap`, the
rule files as `share/alfs-next/rules/*.toml`, and `LICENSE` and `README.md` in
`share/doc/alfs-next/` under the install prefix (`--prefix`
or `CMAKE_INSTALL_PREFIX`); keep them together when copying the program
elsewhere. Display available commands and options
with:

```sh
./build/alfs-builder --help
```

## Configure and create a build plan

Create a local configuration from the example, then edit it to choose the
target profile, architecture, init system, book repositories and branches,
dependency options, and selected add-on packages. Base profiles are `lfs`,
`mlfs`, `blfs-lfs`, `blfs-mlfs`, `glfs`, `slfs-lfs`, and `slfs-mlfs`. MLFS,
GLFS, and the `*-mlfs` profiles use the separate MLFS checkout of the LFS
repository's `multilib` branch:

```sh
cp distro.example.toml distro.toml
```

`distro.toml` is local configuration and is ignored by Git. A value of the
wrong type (`jobs = "8"`, `strip = "yes"`) or `jobs` below 1 is an error;
a key or table this version does not know (often a typo, such as
`strip_binaries` for `strip`) is ignored with a warning on stderr. The default book
directories are `books/lfs`, `books/mlfs`, `books/blfs`, `books/glfs`, and
`books/slfs`. MLFS is cloned separately to `books/mlfs` with
`--branch multilib`; the normal LFS checkout remains independent.
The BLFS and SLFS profiles select which book is the focus while choosing
whether its base is LFS or MLFS. Only the profile's base book is parsed and
checked: `plan`, `add`, `installed --upgradable`, and `menu` read `books/lfs`
for the LFS profiles and `books/mlfs` for the MLFS ones, so the other checkout
may be missing or anywhere. The base checkout must also be the right flavour
of the book: the multilib branch builds the 32-bit (`m32`, `/usr/lib32`)
libraries unconditionally, so an MLFS checkout without them (for example
`mlfs_revision = "13.1"` instead of `"ml-13.1"`) and an LFS checkout that has
them are both refused with a message naming the fix. The x32 ABI is not
supported; the MLFS book dropped it in 2026.

Fetch the configured book repositories:

```sh
./build/alfs-builder fetch --config distro.toml
```

Use `--update` to fast-forward repositories that have already been fetched.

Every command reads `distro.toml` in the working directory by default and uses
built-in defaults when it is missing. A file named with `--config` must exist:
`build`, `fetch`, `prefetch`, `check`, `status`, and `image` stop with an error
for a missing one instead of running with defaults.

To build from a fixed book state instead of the branch tip, pin a book to a
commit, tag, or branch with `[books].<book>_revision` (`lfs_revision`,
`mlfs_revision`, `blfs_revision`, `glfs_revision`, `slfs_revision`, also on
the Profile & Books settings page of `menu`). `fetch` then clones that book
with its full history and checks the revision out (detached), fetching tags,
the rest of a shallow checkout, or the commit itself when the checkout does not
have it yet; `fetch --update` fetches again, so a pinned branch moves to its
remote tip. A revision the repository does not have is an error; the
checkout stays where it was. A pin takes precedence over `<book>_branch`.
Loading `distro.toml` rejects a `<book>_revision` or `<book>_branch` that is
not a plain name and a `<book>_repo` that starts with `-`, since Git would read
them as options. `plan`, `menu`, and
`add` refuse a checkout that is not at its pinned commit, and every plan
records the commit of each book in `book_revisions` (also written to
`ALFS-BUILD.json`). The plan manifest also records `config_hash` (SHA-256 of
the settings `plan` used, without the `[image]` table, plus the `custom_file`
content and the `blfs_overlay` pages), `rule_files`, and `rules_hash` (their paths and contents), so the
menu can tell when a saved plan no longer matches its inputs:

```toml
[books]
blfs_revision = "12.2"      # a tag
lfs_revision = "4f1c2d9e"   # a commit
```

In `menu`, Enter on a revision row opens a picker instead of a text field.
It first offers the configured branch (no pin), the commit checked out now,
the newest release tag of the book, MLFS's `multilib` branch, lists of
branches, tags, and the latest 50 commits, a typed value, and "Fetch now".
The lists show the newest entries first with their dates (commits also with
their subject), 50 at a time with "Show 50 more...", and narrow down as you
type a name, hash, or subject. Each book lists only its useful branches and
tags (for LFS: `trunk`, release branches such as `12.4`, and tags such as
`r12.4`); "Show all" lists the rest. Every value, typed ones included, must
resolve to a commit of the local checkout (`→ a1b2c3d (2026-12-10) Subject`
appears under the field); otherwise the picker says to run fetch. The row
then shows what the pin resolves to, such as `r12.4 → 4f3e2a1 (2025-08-31)`,
and `⚠ checkout differs, run fetch` until `fetch` checks it out. "Fetch now"
(also F5 in a list) fetches the book's branches and tags in the background
without moving the checkout. The menu reads a checkout only when a picker
opens, so it starts quickly and works offline; a book without a checkout
offers only the configured branch and a typed value.

Alternatively, `menu` opens the interactive package selector; `--fetch-books`
fetches missing books first:

```sh
./build/alfs-builder menu --config distro.toml --fetch-books
```

Run just one host requirements script manually, without creating a build plan,
by selecting `lfs` or `mlfs`:

```sh
./build/alfs-builder check --book lfs --config distro.toml
./build/alfs-builder check --book mlfs --config distro.toml
```

### Run commands from the menu

The `7:COMMANDS` tab runs `alfs-builder` subcommands without remembering their
options. It offers `fetch`, `check`, `doctor`, `plan`, `prefetch`, `build`,
`status`, `report`, `image`, `pack`, `installed`, `files`, `owner`, `add`, and
`remove`. The left column lists the commands; `Enter` opens the selected
command's form, which is generated from the same description the command line
uses (`core::CommandSpec`), so the form and `--help` always agree. Common
options are shown, advanced ones (such as `--config`) are folded under
`Advanced options`. Defaults come from the loaded `distro.toml` where an option
has one (`check --book` follows the profile's base book, `--config` is the
menu's own file) and are marked `(from distro.toml)`; changed values are
highlighted and marked `*`. `Enter`/`Space` toggles a flag or list entry,
`Left`/`Right` cycles a choice, `Enter` on a text value opens a one-line
dialog, `Del` restores one default and `d` all of them. A form taller than the
window scrolls with the cursor (`▲ n more` and `▼ n more` count the hidden
rows; the `build` pre-flight scrolls with the form and stays in view while the
cursor is near the top). The option-name column is as wide as the longest
name, and the line below the form names the selected option and explains it. An option that only
works together with another one (`installed --plan` needs `--upgradable`,
`add --base` needs `--register`) is dimmed and marked `(needs --NAME)` and left
off the command line until that option is set; options that exclude each other
(`--live` and a changed `--rootfs`) stop the run with a message. Below the form, the
equivalent command line is shown, shell-quoted, as you would type it.

`r` (or the `Run` row) starts the command as a child process,
`alfs-builder --events fd:3 <command> ...`; the menu never runs a command
in-process. The output panel shows the live standard output and error (error
lines in red), the status (`running`, `ok`, `failed (exit N)`, or
`stopped (SIGINT)`), and a summary of the command's `step` events. `s` stops
the command: `SIGINT` to its process group, then `SIGTERM` after five seconds.
`Up`/`Down`, `PgUp`/`PgDn`, and `Home` scroll the output, `End` follows new
output again, `r` runs the command again, and `Esc` returns to the form while
the command keeps running (`o` shows its output again). Commands with options
marked dangerous ask for confirmation first. Leaving the menu terminates a
command that is still running, except `build`, which runs detached (below).

`fetch` shows one step per book and the clone progress of `git` as a live last
line; after a successful fetch the menu reloads every book tab (LFS or MLFS,
BLFS, GLFS, SLFS, and the custom file) and the revision lists, keeping the
selection. A command that reads the menu's `distro.toml` (`fetch`,
`check`, and `plan`) first checks the menu's unsaved settings; when the file
does not hold them, it asks: `s` saves them and runs, `r` runs with the file as
it is, `Esc` cancels. When `plan` succeeds, the output panel switches to its
summary (build steps, estimated SBU, disk space, profile, and a scrollable,
numbered list of the warnings; the footer shows which rows are visible, such
as `rows 14-26 of 47`); `Tab` switches between the summary and the
output. The command list marks the saved plan (the `--out` directory) as
`fresh`, `stale`, `unknown` (an older plan without input hashes), `missing`, or
`unreadable`, and the `plan` form lists why it is stale (`distro.toml changed`,
`rule files changed`, a book that moved to another commit, was fetched after
the plan, or is gone) with the plan's totals.

#### Workflow view

The tab opens on a workflow view in the right panel: one row per step of
`fetch` → `check` → `plan` → `build`, each marked done (`✓`), out of date or
half finished (`!`), failed (`✗`), running (`▶`), or still to do (`·`):

- `fetch`: how many of the configured books are checked out, and which are missing;
- `check`: the last `check` run from the menu (the run history), out of date
  when books were fetched after it;
- `plan`: the saved plan's state (fresh with its package count, stale with the
  reasons, missing, or unreadable);
- `build`: the build of `logs/events.jsonl` (running with its progress and
  current package, built, stopped, failed, or interrupted).

The step to do next is marked `next` and selected. `Up`/`Down` select a step
and show its details, `Enter` opens its form, `r` runs it with the form's
values, `f`, `c`, `p`, and `b` jump to a step's form, `a` opens the build
dashboard, and `Esc` (or `w`) shows the command list; `w` there shows the
workflow view again.

#### Status and report views

`status` and `report` show their result as a table instead of text (`Tab`
switches to the plain output and back); their forms show `--plan`, `--rootfs`,
`--logs` (and `--test-level` for `status`) first.

- The status view shows the setup phases recorded in the checkpoint (`✓` done,
  `·` pending), the counts of packages that are up to date, to build, and to
  rebuild, the remaining estimated SBU and disk space, and the next package.
  The table lists each package with its `--resume` action (`✓` up to date,
  `·` build, `↻` rebuild) and the reasons, such as a changed dependency or the
  completed units of a grouped recipe. It starts with the packages still to
  build (all of them when nothing is left); `f` switches between those and
  every package.
- The report view shows packages completed out of the total, the total time,
  the measured 1 SBU baseline, estimated against measured SBU and disk space,
  and the largest peak memory. The table has, per package, the state icon, the
  estimated and measured SBU, their ratio (yellow above 1.1, red above 1.5,
  green below 0.9), the time, the estimated disk space, the measured rootfs
  change, and the peak memory. `o` sorts by plan order, time, peak memory, SBU
  ratio, or disk growth; `f` shows only measured packages.

In both views `Up`/`Down`/`PgUp`/`PgDn`/`Home`/`End` select a package,
`Enter` or `l` opens its log (`<logs>/packages/<node>.log`) in `$PAGER`, and
`r` runs the command again (the selected row is kept). On the build dashboard,
`v` runs `report` for the followed build's plan, rootfs, and logs once the
build is no longer running.

#### Save as default

`s` in a command form saves the options that differ from their defaults as the
new defaults, after a question that lists each value and where it goes. An
option that takes its default from `distro.toml` (`--jobs`, `--test-level`,
`--source-cache-dir`, `--package-format`, `--package-dir`, `--track-method`,
and the `image` options) is written there, through the Settings page, so it shows up in
SETTINGS too. Every other option is saved for its command in
`.alfs-menu/defaults.json` next to the menu's `distro.toml`, and the form marks
it "(saved default)". Saving an option at its command-line default removes it
from that file again. The defaults only change the forms; `alfs-builder` on the
command line does not read `defaults.json`.

#### Run history

Every command the menu runs (except `build`, which has its own dashboard and
`logs/events.jsonl`) is recorded in `.alfs-menu/` next to the menu's
`distro.toml`: `history.jsonl` keeps the last 200 runs (command line, start and
end time, status, duration, and the summary) and `runs/` their full output.
`h` in the command list or a form shows the history, newest first, with the
details and summary of the selected run. `Enter` loads the run into its
command's form, `r` loads it and runs it again (through the usual questions and
the `add`/`remove` preview), `v` shows its output in the menu with the same
log view as the build dashboard (search, `n`/`N`, `e`; `Esc` returns to the
history), `l` opens it in `$PAGER`, and `Esc` returns.

#### Prefetch, image, and pack

- `prefetch` shows `--plan`, `--sources`, `--cache-dir` (from
  `[build] source_cache_dir`), `--jobs`, and `--verify-only`. While it runs,
  the panel's footer counts the artifacts done (`12/40 <file>`); the summary
  lists how many were already valid, came from the cache, were downloaded, or
  failed, and names each failed artifact. A failed run shows its summary too.
- `image` shows `--plan`, `--rootfs`, `--output`, `--format`, `--boot`, and
  `--dry-run`; the size, ESP size, kernel command line, initramfs, logs, and
  config are advanced. The output, boot mode, size, ESP size, and command line
  default to the `[image]` settings; `--format` stays unset so that a `.qcow2`
  output still selects qcow2. When the output file exists (and `--dry-run` is
  off), the menu asks before replacing it (`y` overwrites). Each phase (staging,
  initramfs, partition table, root filesystem, boot loaders, qcow2 conversion)
  is a step in the panel, and the summary names the output and its size.
- `pack` shows `--plan`, `--rootfs`, `--format` (required; from
  `[build] package_format` unless it is `none`), and `--out` (from
  `[build] package_dir`). The footer counts the packages; the summary gives the
  number of packages, the directory, and their total size, and warns when no
  package has a saved manifest.

#### Installed packages: installed, files, owner, add, and remove

- `installed` lists the target's installed database as a summary (node ID,
  version, explicit or dependency); with `--upgradable` it lists the packages
  the books (or `--plan`, `--selected`) have newer versions of.
- `files` and `owner` show their result as a summary (the counts and size of a
  package's files; the packages that own a path). `Enter` on the package of
  `files` (and of `remove`) opens a filterable list of the packages in the
  `--rootfs` database (`/` with `--live`); for `remove`, each pick adds one
  package.
- `add` and `remove` change the target, so the menu runs them as a preview
  first: `r` starts the command with `--dry-run`, and its summary shows what
  would change (the packages to build or record; the packages, dependents, and
  orphans to remove, with the warnings). A bar below it asks `APPLY?` with the
  command line: `y` runs it for real, the scroll keys and `Tab` browse the
  preview, any other key cancels. A preview that fails (a package still needed
  without `--recursive`, a missing manifest) asks nothing. `add --register`
  gets `--yes` on the confirmed run, because the menu has no terminal to answer
  its question. `--live` and `remove --force` are dangerous options and are
  confirmed before the preview. With `--dry-run` set in the form, the command
  runs once, as a preview only.

#### Build from the menu

The `build` form shows the everyday options (`--plan`, `--rootfs`, `--jobs`,
`--test-level`, `--resume`, `--break-at`, `--verbose`); the rest are under
`Advanced options`, where `--source-cache-dir`, `--track-method`,
`--package-format`, and `--package-dir` (also in the `add` form) start from
`[build]` of `distro.toml`. `Enter` on `--break-at` opens a list of the plan's
packages: type to filter, `Enter` picks one, `Del` clears it.

Above the form, a pre-flight check runs whenever the form is shown (`c` runs it
again):

| Check | Blocks the start when | Warns when |
| --- | --- | --- |
| Build plan | the plan directory is missing or unreadable | the plan is stale or has no input hashes |
| Other build | another build holds the rootfs lock, or the menu's build is running | |
| Root password | the plan builds a base system and `[system].root_password_hash` is empty | (a dry run only warns) |
| Host tools | `doctor` (run in the background) reports a missing tool | `doctor` warns, or it failed and `--skip-tool-check` is set |
| Disk space | | the rootfs filesystem has less free space than the packages still to build need (estimate) |
| Sources | | source files are in neither the rootfs `sources`, `--cache-dir`, nor the configured caches (run `prefetch`, or let the build download them) |

A blocking problem disables `r` and says what to do first. Warnings (or a
`doctor` that is still running) ask once more: `y` starts anyway. A dry run
only checks the plan, the lock, and the root password.

`r` starts the build detached, as its own session and process group, with
`--events logs/events.jsonl`, and its standard output and error in
`logs/build-output.log`: closing the menu does not stop it. The dashboard
replaces the form:

- the header shows packages done out of the total with a gauge, the elapsed
  time of this run, on a resumed build also the `total` (this run plus the
  times earlier runs measured for the packages it skips, as `report` adds
  them), the SBU-based ETA, and the current package and step;
- the left column lists every package with its state (`✓` done, `▶` building,
  `✗` failed, `·` waiting, `↷` skipped by `--resume`), its measured time and
  SBU (for a skipped package the time the earlier run measured), or the
  estimate (`~`) for packages still to build;
- the right column shows the current package's log
  (`logs/packages/<node>.log`, or `build-output.log` before the first package)
  and follows its end while it is written (`FOLLOW` in its status row);
  `Up`/`Down`/`PgUp`/`PgDn` (or the mouse wheel over the list) show another
  package's log, `End` follows the build again;
- the footer shows the peak memory and its package, and the rootfs size against
  the plan's estimate. After a failure it names the package and its place in
  the plan, for example `Failed preparing sources for blfs:keyutils (package
  131/397)` when its sources could not be downloaded or verified.

The whole log of every package can be read in the menu, also logs of tens of
MB (only the line offsets are kept in memory, and the text is read a window at
a time). `Tab` moves the keyboard between the package list and the log, and
`Enter` on the list opens the selected log over the whole width; `Esc` (or
`Tab`) goes back to the list. In the log:

| Key | Action |
| --- | --- |
| `Up`/`Down` (`k`/`j`), `PgUp`/`PgDn`, mouse wheel | scroll; scrolling up stops following |
| `Home` (`g`) | first line |
| `End` (`G`) | last line, following the log again |
| `/`, `?` | search forward or backward (a term with an upper-case letter matches case-sensitively); matches are highlighted |
| `n`, `N` | next or previous match (the search wraps around the file) |
| `e`, `E` | next or previous error line (`error:`, `fatal:`, make's `Error 1`, `FAILED`, `[ERROR]`); from the end of the log, `e` finds the first one |
| `l` | open the log in `$PAGER` instead |

The status row shows the lines in view (`lines a-b/n`), `FOLLOW`, the line of
the last match, and the search term. While the log is read away from its end,
it stays on that package even when the build moves on.

`s` stops the build safely: `SIGINT` to its process group. The current package
is interrupted and recorded as failed, the checkpoint is saved, and
`--resume` builds it again. A second `s` sends `SIGTERM`. `p` stops after the
current package (`SIGUSR1`). `l` opens the selected package's log (or
`build-output.log`) in `$PAGER` (default `less`). When the build stops or
fails, `r` resumes it (the same command line with `--resume`), and after a
failure `t` retries only the failed package (`--resume --break-at` the package
after it). `Esc` returns to the form while the build keeps running; `o` (on
`build`) or `a` (in the command list) shows the dashboard again. When a
followed build ends, the menu rings the terminal bell and, if `notify-send` is
installed, sends a desktop notification.

When the menu starts and `logs/events.jsonl` belongs to a build that is
running, stopped, failed, or was interrupted (its process is gone without a
`finished` event), the menu opens the Commands tab and asks whether to attach:
`a` replays the event file and follows the build live. A build holds an
exclusive lock on the rootfs (`<rootfs>/var/lib/alfs/lock`, holding its pid),
so two builds never write the same rootfs; the pre-flight reports the holder.
`deploy`, `image`, and `pack` take the same lock shared: they run together,
but not while a build, `add`, or `remove` changes the rootfs.

The menu also edits the base profile, distribution name, target architecture,
init system, parallel job count, and whether to run package test suites. The
profile-selected LFS or MLFS base is included automatically; the book tabs
select additional content. Package menus follow the book's part and chapter
titles, with package titles shown as selectable entries; grouped sections such
as Xorg Input Drivers appear as nested menus. The top navigation provides
one base-book tab, `1:LFS` or `1:MLFS` after the selected base system, then
`2:BLFS` through `5:CUSTOM`, a dedicated `6:SETTINGS` tab, and a `7:COMMANDS`
tab (see "Run commands from the menu"); `1`–`5` / `F1`–`F5` switch to a book,
`6` / `F6` opens Settings, and `7` / `F7` opens Commands. The base tab's
header names the branch or pinned revision, such as `MLFS (m64+m32,
multilib)`, and says when that book is not fetched. Changing the base system
(or choosing the GLFS focus, which forces MLFS) re-parses only the base book;
the add-on selection stays. The title badge and the book
tabs share a single top bar, so the package browser and `PACKAGE INSPECTOR`
fill the available height between that bar and the bottom action/status bar.
Settings opens a jhalfs-style main menu in five groups: Target System
(Profile & Books, Dependencies, System Identity & Locale, Console, Network,
Kernel & Storage), Build Process (Build & Optimization, Sources & Downloads,
Outputs & Packaging), Disk Image, Book Commands (Book Placeholders: one
row per value the selected and pulled-in packages ask for, such as
`<username>`, prefilled with its configured value or `[system]` default and
saved to `[replaceables]`), and Accounts (Users & Passwords: the root
password and the `[[users]]` entries, see "Users, passwords, and sudo"). Selecting a category opens its own
scrollable submenu with `(Top) -> Settings -> ...` breadcrumbs; `Esc`,
`Backspace`, or its back entry returns to the Settings Main Menu.
Settings are never edited in place: `Enter` on a value opens a small dialog.
Values with presets (time zone, locale, keymap, console font and log level,
root device and filesystem, architecture, jobs, download limits, disk sizes,
DNS servers) list them together with `Custom value...`; other values open a
one-line text dialog directly. `Enter` validates and applies the value, `Esc`
cancels. An optional setting that is not set is shown dimmed in parentheses,
such as `(none)` or `(kernel default)`, so it never looks like a user value.
Pressing `/` in the package browser opens a compact `SEARCH PACKAGES` dialog
docked at the top right (so it never hides the results) without giving up a permanent search row: typing filters the list live,
`Enter` (or `ArrowDown`) applies the filter and returns to the list, and `Esc`
clears the filter and closes the modal. While a filter is active, a
`[Filter: "..."]` badge in the book/breadcrumb header shows the query, and
`Esc` or `Backspace` outside a text field clears it again.
Search results are global across books and temporarily leave the hierarchical
folder path. Clearing search, pressing Escape after editing, or pressing
Backspace outside a text field restores the saved folder path and selection;
selected-only mode can be combined with search filtering. When a package list
is longer than the screen, `▲▲▲▲▲▲▲▲▲▲▲` / `▼▼▼▼▼▼▼▼▼▼▼`
indicator rows above and below the list show whether more entries exist in
either direction.
Grouped book pages that build many packages in sequence open like folders:
Xorg Libraries, Applications, Fonts and Legacy, XCB Utilities, KDE Frameworks,
Plasma, and in GLFS/SLFS e.g. GStreamer, Vulkan-SDK, OpenCL-SDK, Speex and the
Hyprland libraries. The parser recognizes `for package in $(... LIST)`,
`while read ... done < LIST`, and `for package in {brace,expanded} glob-*`
loops, package lists in any section (`md5 file`, `md5 dir/ file`, or bare
paths), and the download base from `wget -B URL` or `url=URL`. Each member
becomes its own resumable build step with its own source artifact; each
member package can be inspected (archive, URL, checksum, build position) and
selected on its own. Selecting some members stores `<group>/<member>` IDs such
as `blfs:xorg7-lib/libX11` in `distro.toml`; planning then builds only those
members, unless the whole group is selected or another scheduled package
depends on it. Selecting every member collapses to the group ID. Folder and
group rows show their selection state: `[*]` everything selected, `[~]` some
selected, `[+]` nothing selected, followed by a `(selected/total)` counter.
`add` and the installed database keep track of partially installed groups.
Space on a folder or group toggles all of it.
In the package browser, `a`/`n` select or deselect every non-base package below
the focused folder (or, on a package row, in the opened folder), and `g` opens the real folder containing a focused package
from search or selected-only results. Use `h`/`j`/`k`/`l` to navigate folders
and entries, and `G` to move to the last entry. Press `?` on a package for a
full-screen package and dependency-chain details view (Up/Down or `j`/`k` by
line, PgUp/PgDn or Space by page, Home/End or `g`/`G`); Escape, `q`, or `?`
closes it. `s` toggles selected-only mode, `i` (or F9) toggles the inspector
pane, `J`/`K` scroll the inspector pane by one line and `]`/`[` by one page
(the inspector header shows the position while it is scrollable). On every
tab, `Ctrl+S` saves `distro.toml` and keeps the menu open (a green
`Saved to distro.toml` line confirms it), and F10 saves and exits. Long inspector and details lines (URLs, checksums, dependency
lists) are word-wrapped to the available width, so horizontal scrolling is
never needed. The layout adapts to the terminal size: the inspector is
shown automatically from 100 columns (about 40% of the width, 36–72 columns)
until `i` overrides it; below 100 columns the title badge is hidden, the
status summary and the key hints shorten to what fits, below 80 columns the
buttons use short labels, settings inputs line up in one column, and windows
smaller than 60x16 show a "Terminal too small" notice. The inspector and the `?` details list every dependency
with its state (`[X]` selected, `[D]` pulled in, `[B]` base, `[ ]` not selected,
`[?]` not buildable), including runtime (post-install) dependencies. The bottom
bar shows context-sensitive key hints. Pressing Esc at the top level asks for
confirmation (`Y` discard, `S` save & exit, `N` keep editing) instead of
silently discarding the session.
The package inspector shows documented estimated build time in SBU and
installed disk space when available, and the status bar updates both totals as
packages and recommended or optional dependencies are selected.

Per-package "Systemd Unit" / "Boot Script" sections (BLFS, GLFS, SLFS) are not
separate menu entries: for the configured init system their
`make install-<unit>` and `systemctl enable` commands become post-install steps
at the end of the owning package. The matching tarball
(`blfs-systemd-units-<version>.tar.xz` or `blfs-bootscripts-<version>.tar.xz`,
taken from the book's own page or version entity) is added to the package's
downloads and extracted into a temporary directory under `/sources` just for
these steps. Commands that start, stop, or reload a service are dropped
because they only make sense on the running system; a failing
`systemctl enable` never fails the package.

The `[dependencies]` section selects the `mta` provider for the virtual
`server-mail` dependency (`postfix`, `sendmail`, `exim`, or `""` to leave it
unresolved with a warning). The BLFS link to its "Graphical Environments"
chapter (`x-window-system`) is another virtual dependency: it resolves to
`xorg-server`, so packages that need an X server are built after it. The
`[build]` section supports `del_la_files` to
remove regular libtool `.la` files under `/usr/lib` and `/usr/local/lib` after
successful chroot package builds; files in `ImageMagick` directories are
preserved. The same setting can be enabled for a build with `--del-la-files`.

The `[system]` section in `distro.toml` configures `hostname`, `timezone`,
`locale`, `keymap`, `paper_size` (`A4` or `letter`), `kernel_config`,
`kernel_package_options` (see "Kernel options the packages ask for"),
`root_device`, `root_fstype`, and the network: `network_mode` chooses
`none` (the default: no network files), `dhcp`, or `static`. With `dhcp` the
DHCP server provides the address, gateway, DNS servers, and domain: systemd
targets get `/etc/systemd/network/10-eth-dhcp.network`, SysV targets
`/etc/sysconfig/ifconfig.<device>` using the BLFS `dhcpcd` bootscript (select
`blfs:dhcpcd`; the build warns when it is missing). With `static`, the
`ip_address` (prefix `/24` when omitted, `/64` for an IPv6 address), `gateway`, `dns_server`,
`secondary_dns_server`, and `domain_name` go to
`/etc/systemd/network/10-eth-static.network` or an `ipv4-static`
`ifconfig.<device>` file. `network_device` names the interface; empty matches
every wired interface on systemd and means `eth0` on SysV. A configuration
without `network_mode` but with an `ip_address` uses `static`.
Outside DHCP mode the network values also replace the standard LFS/MLFS
example placeholders in existing systemd network and resolver files; files
without a recognized placeholder are left unchanged. Each placeholder is
replaced once in the original text, so values that contain the book's own
addresses (an `ip_address` of `192.168.0.20`, a `dns_server` of
`192.168.0.10`) come out exactly as configured. With a `dns_server`
(and not in DHCP mode), a SysV target also gets an `/etc/resolv.conf` and a
systemd target a `/etc/systemd/resolved.conf.d/50-alfs-dns.conf` drop-in,
unless the file already exists.

The console uses `keymap`, the optional `console_font` (for example
`Lat2-Terminus16`), and `console_loglevel` (1-8; 0 keeps the kernel default).
systemd targets get them in `/etc/vconsole.conf` and, for the log level,
`/etc/sysctl.d/50-alfs-console-loglevel.conf`; SysV targets get
`/etc/sysconfig/console`. Because that file is read by the shell, `keymap` may
hold only letters, digits, and `. _ + - /`, `locale` only letters, digits, and
`. _ @ -`. `fstab_file` names a host file that is installed as
`/etc/fstab` instead of the one generated from `root_device` and
`root_fstype`. `locale_set` chooses the glibc locales: `full` (the default)
runs `make localedata/install-locales`, `minimal` installs only the book's
list of test locales plus the configured `locale`.

At build time, `distro.toml`'s
explicitly configured `hostname`, `timezone`, `locale`, `keymap`,
`console_font`, `console_loglevel`, `fstab_file`, `kernel_config`,
`root_device`, `root_fstype`, and network values override their
corresponding build-plan settings. This lets you change or clear `kernel_config`
without regenerating the plan. `paper_size` and `locale_set` are different: they
change parsed package command strings during planning, so regenerate the plan
after changing them.

Generate a plan directory (the default output is `build-plan/`). It contains a
`manifest.json` with global profile, architecture, init-system, book revision,
and host-check metadata, plus one ordered JSON file per build node under `nodes/`.
Node files are individually content-addressed by SHA-256 build inputs, so
inserting a package does not change hashes of existing packages. The plan
includes all profile-selected LFS or MLFS base steps in book order, records
checked-out book revisions, and resolves selected add-on packages and their dependencies. Missing required
dependencies and ambiguous references stop planning with an error. Identified
non-package sections with executable commands are scheduled when selected or
referenced by a package. References to sections without executable commands
are reported as warnings and are not scheduled.
Package dependencies come only from `required`, `recommended`, and `optional`
paragraphs in the package overview. Links marked `role="runtime"` (the books'
"Postinstall"/"runtime" dependencies such as `cups-filters` for CUPS or
`harfbuzz` for FreeType) are scheduled with the package but add no build-order
edge, which removes artificial cycles. External `ulink` references to rendered
pages such as `x7lib.html` are mapped to their section (`xorg7-lib`) through the
page's `<?dbhtml filename?>` instruction. When a short reference matches several
books, the inactive LFS/MLFS base and (outside the `glfs` profile) GLFS are
ignored, and the profile's companion book (GLFS for `glfs`, otherwise BLFS) wins. The parser ignores admonitions, inactive
revisions, and `xref role="nodep"` links; illustrative links introduced by
“such as”, “for example”, or “e.g.” are not scheduled. Nested itemized-list
items are evaluated separately, and disjunctive `or`/`and/or` alternatives
select only the first valid choice while conjunctive lists retain every link.
The plan embeds the exact `version-check.sh` script from the profile's LFS or
MLFS Host System Requirements section, so the build machine does not need the
same book checkout. Build execution starts with that check; a nonzero script
exit or any reported `ERROR:` or `FATAL:` stops the build before package
commands run. The script runs in a temporary directory to keep its compiler
output, including `a.out`, out of the project and caller's working directory.
Plans created before the host-check script was embedded must be regenerated
before they can be built.

```sh
./build/alfs-builder plan --config distro.toml
```

Use `--out` to choose another output directory, `--rules` to select a different
cycle-breaker rules file, or `--fetch-books` to fetch missing book
repositories before planning.
A relative rules path (the default `rules/cycle_breakers.toml`, and
`--opt-blacklist`) that does not exist under the working directory is taken
from the alfs-next installation: next to the executable (`build/../rules` in a
source checkout), `share/alfs-next/rules`, then the source tree alfs-builder was
built from. So `plan` run from a separate work directory, such as the menu's
project directory, still uses the shipped rules; the manifest records the
absolute paths. When no cycle-breaker rules file is found, `plan` and `add`
stop instead of producing a plan without its pass-1 nodes and book corrections.
The generated-plan summary includes total estimated SBU and installed disk
space parsed from package documentation. SBU values are relative build units,
not wall-clock durations.

### Which book commands a plan runs

A package runs its installation sections, the BLFS `qt5-prefix`/`qt6-prefix`
sections (such as `export QT6PREFIX=/opt/qt6`), and its configuration
sections, in book order. LFS and MLFS configuration must succeed; in BLFS,
GLFS, and SLFS a failing configuration command is logged and the build goes on.
The plan leaves out:

- reader-only commands (`role="nodump"`) and optional documentation builds
  (`remap="doc"`, such as doxygen or texlive manuals);
- book introductions (BLFS and SLFS `introduction/`; GLFS keeps only its
  `/etc/profile` page) and placeholder pages;
- configuration that needs a booted system (starting services, `xrandr`,
  `kinit`, database clients, background daemons), a user's home directory
  (`~/.xinitrc`), or a password typed at the terminal (`kdb5_util create`
  without `-P`), and configuration examples the book offers to adapt (BLFS
  firewall scripts, Kea and DHCP samples, SLFS PrismLauncher's JDK switch).

Test commands (`remap="test"` on the screen too) only run with
`[build].test_level`, and their failures are tolerated.

Values the book leaves to the reader are filled in when they are known: paper
size, the language, territory, and charmap parts of `[system].locale`,
`<PREFIX>` as `/usr`, `<N>` as the job count, and a placeholder password.
Values only you know go into `[replaceables]` of `distro.toml`, keyed as the
book writes the placeholder (or with `alfs-builder menu`, under Settings ->
Book Placeholders, which lists the placeholders of the selected packages):

```toml
[replaceables]
"<username>" = "pkr"   # usermod -a -G lpadmin <username>; root: <LOGIN> in /etc/aliases
"<wlan0>" = "wlp2s0"   # systemctl enable wpa_supplicant@<wlan0>
"<new-password>" = "s3cret" # mysqladmin -u root password <new-password>
```

A password placeholder (a name with `password`, `secret`, or `passphrase`,
such as `<password>`, `<new-password>`, or Tripwire's `<site-password>`) is
`alfs-default` unless `[replaceables]` sets it, so its commands always run. The
Book Placeholders page still lists each one with the packages that use it, so
you can replace the default before you plan and build; an empty value goes back
to `alfs-default`. An interactive password prompt the book leaves unanswered
gets the `<password>` value. A `distro.toml` holding such a password is saved
with mode 0600, like one holding password hashes. The value is plain text in
`distro.toml` and in the commands of the plan.

`rules/placeholders.toml` maps the other spellings of a value onto one key
(`<LOGIN>`, `<loginname>`, and `<user>` are `<username>`; `<yourdomain>` is
`<example.org>`) and gives defaults built from `[system]`: `<hostname>`,
`<example.org>` (`domain_name`), the Kerberos realm `<EXAMPLE.ORG>`, the FQDN
`<belgarath.example.org>`, SDDM's keyboard list (from `keymap`), and
`<username>` (the first `[[users]]` entry, see "Users, passwords, and sudo"). A
default whose setting is empty has no value, and there is no default for a
network interface. An empty `[replaceables]` value keeps a
default's commands out. In a configuration section an unbracketed default
such as the `wlan0` interface counts as the placeholder `<wlan0>`.

A command runs when every placeholder in it has a value. One that still needs
a value of yours is left out, and `plan` warns:

```text
[WARN] Book commands of blfs:cups that need <username> were left out; set them in [replaceables] of distro.toml and plan again, or run them by hand after the build.
```

The values are part of the commands, so changing one changes the hash of the
packages that use it, and `build --resume` rebuilds them.

### Kernel version

The LFS and MLFS books pin one kernel release. `[system].kernel_version`
builds another one:

| Value | Kernel |
|---|---|
| `book` (default) | The book's version. |
| `latest` | The newest stable release on kernel.org. |
| `latest-lts` | The newest longterm release that is not end-of-life. |
| `X.Y` or `X.Y.Z` | That release, for example `6.18` or `6.18.2`. |

`alfs-builder fetch` (and `plan --fetch-books`) resolves the value: it reads
`https://www.kernel.org/releases.json` for `latest` and `latest-lts`, and takes
the tarball's SHA-256 from the series' `sha256sums.asc`. The result goes to
`alfs-versions.lock` next to `distro.toml`:

```text
Kernel latest resolved to 7.3.9; recorded in alfs-versions.lock
```

`plan` uses only the lock file, so planning stays offline and reproducible;
it stops with an error when the lock does not match `kernel_version` yet. Run
`fetch` again to move `latest` to a newer release. The plan's staleness hash
covers the locked version, and the kernel's node hash covers its tarball, so
`build --resume` rebuilds the kernel after a change.

The override replaces the book's `linux-*` entities (version, URL, size) and
gives the tarball the SHA-256 checksum instead of the book's MD5.
`[system].kernel_headers` chooses the Chapter 5 Linux API headers: `same`
(default) uses the same release as the kernel; `book` keeps the book's
version. The book's kernel configuration steps are kept as they are, so a much
newer kernel may need its own `kernel_config`.

The menu sets both under Settings -> Kernel & Storage. The page shows the
book's version and, for a keyword, the locked release or "resolved by the next
fetch".

### Kernel options the packages ask for

Many BLFS, GLFS, and SLFS pages have a "Kernel Configuration" section
(`role="kernel"`) with an `mconf`-style screen of the options the package
needs, for example qemu:

```text
[*] Virtualization --->                                [VIRTUALIZATION]
  <*/M>   Kernel-based Virtual Machine (KVM) support            [KVM]
  < /*/M> KVM for Intel (and compatible) processors support [KVM_INTEL]
```

Every page's screens are read while the books load: the generated ones
(`*-kernel.xml`, written by the books' `kernel-config.py`) and hand-written
ones (`[CONFIG_INPUT_EVDEV]`). A page that only points to another page's
section (`wpa_supplicant` -> "Configuring the Linux Kernel for Wireless")
gets that page's options. The marker says which states the book accepts:

| Marker | Meaning | The build |
|---|---|---|
| `[*]`, `<*>`, `-*-`, `(X)` | built in | sets `y` |
| `<*/M>` | built in or module | sets `y` unless it is already `y` or `m` |
| `<M>` | module | sets `m` |
| `[ ]`, `< >` | off | sets `n` |
| `< /M>` | off or module, never built in | turns a `y` into `m` |
| `< /*/M>`, `[ /*]` | optional (hardware, or "for your CPU") | nothing |
| `(value)` | a string or number, such as `LSM` | nothing: listed as a value to choose |

An option whose prompt is indented under an optional one (Mesa's
`DRM_AMDGPU_SI` under `< /*/M> AMD GPU`) is set only when that option is on.
When several planned packages ask for the same symbol, the states they accept
are intersected (`<*/M>` and `[*]` give `y`); packages that exclude each other
(`y` against `n`, two different values) are a conflict: the option is left as
configured and `plan` warns.

`[system].kernel_package_options = true` makes `plan` give the kernel node the
merged settings of the planned packages (they are part of the kernel's node
hash, so selecting another package rebuilds the kernel on `--resume`). After
the configured `kernel_config` (or `make defconfig`), the kernel build sets
them with `scripts/config`, runs `make olddefconfig`, and writes
`[KERNEL-OPTIONS] CONFIG_X is n, wanted y` to the package log for every setting
the result does not hold (a symbol this kernel version lacks, or a dependency
nobody asked for); the build goes on. The default is `false`: the kernel is
built from the `.config` alone.

`alfs-builder kernel-options` lists the merged options of a plan, one per
symbol, grouped by what the build does, with the asking packages in
parentheses; `--fragment FILE` also writes them as a Kconfig fragment for your
own kernel tree (`scripts/kconfig/merge_config.sh .config FILE`):

```text
Built in or module:
  CONFIG_KVM                       <*/M>    (blfs:qemu)
      Virtualization > Kernel-based Virtual Machine (KVM) support
  CONFIG_TUN                       <*/M>    (blfs:qemu)
      Device Drivers > Network device support > Universal TUN/TAP device driver support

Optional:
  CONFIG_KVM_INTEL                 < /*/M>  (blfs:qemu)
      Virtualization > KVM for Intel (and compatible) processors support
      # Enable the option for your CPU:

Kernel build: 42 applied by the kernel build
```

In the menu, Settings -> Kernel & Storage has the switch, and Settings ->
Kernel Options of Packages lists the options of the selected and pulled-in
packages the same way (no plan needed), with the details of the focused row.

### Users, passwords, and sudo

The LFS book leaves the root password to the reader (`passwd root` is not run),
and the BLFS book creates no regular user. `distro.toml` sets both; only
crypt(3) hashes are stored, never a plain-text password. The root password is
required: `build` refuses a plan with base-system (LFS or MLFS) packages while
`[system].root_password_hash` is empty, because the new system's root account
would otherwise have no usable password (`build --dry-run` only warns, and
`add` needs none, since it builds into an existing system):

```toml
[system]
root_password_hash = "$6$..."   # openssl passwd -6, or the menu

[[users]]
name = "pkr"
groups = ["wheel", "audio", "video"]
shell = "/bin/bash"
password_hash = "$6$..."
sudo = "nopasswd"               # "none", "password", or "nopasswd"
expire_password = false
```

Loading the file accepts SHA-512 (`$6$`) and yescrypt (`$y$`) hashes and rejects
anything else. In `alfs-builder menu`, Settings -> Users & Passwords adds,
edits, and removes users and sets the root password: a password is typed twice
(hidden) and hashed with SHA-512 by libxcrypt inside alfs-builder; it is never
written anywhere or passed to another program. When `distro.toml` holds a
password hash, saving it (from the menu) gives it mode 0600, so other users of
the build host cannot read the hashes; saving always replaces the file in one
step, so a full disk leaves the previous file intact.

`build` applies the accounts inside the target as root, in two passes. The
users pass runs right before the first package after the base system (LFS/MLFS
has installed shadow by then), so book commands that name `<username>`, such as
CUPS' `usermod -a -G lpadmin <username>`, find the user: an existing user gets
its shell and supplementary groups appended (`usermod -a -G`, so memberships
that packages added stay), a new one is created with `useradd -m`, groups that
do not exist on the target yet are skipped with a warning, the passwords go
through `chpasswd -e` from a mode-0600 file that is deleted right after the
step, and `expire_password` runs `chage -d 0`. The final pass after the last
package repeats this (now with the groups later packages created) and writes
`sudo` rules to `/etc/sudoers.d/<user>` (mode 0440) once `visudo -cf` accepted
them; `sudo = "none"` removes a rule alfs-next wrote earlier. Each pass keeps
its settings hash in `logs/build-state.json`, so `build --resume` skips it while
the settings are unchanged and applies it again when they change; a user or
group removed from the list is not removed from the target. `plan` warns when a user asks for sudo but no sudo package is planned
(select `blfs:sudo`). The password hashes do not make a plan stale; the user
names and the sudo choice do (they feed `<username>` and that warning). The
step's output is in `logs/accounts.log`.

## Execute a plan

Execute the plan directory in the target root filesystem. The default root filesystem is
`/mnt/lfs`; after successful execution, the tool creates the single compressed
installable artifact `alfs-rootfs.tar.zst`:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs
```

Downloaded source archives and patches can be reused across clean rootfs builds
with `--cache-dir`. The directory is optional; when omitted, sources are fetched
as needed. The same setting can be saved as `[build].cache_dir` in
`distro.toml`. Cached files are checked against the book's checksum before
reuse, and empty or invalid entries are discarded and downloaded again:

```sh
./build/alfs-builder build --config distro.toml --cache-dir /var/cache/alfs/sources
```

Downloads retry transient failures (timeouts, connection errors, HTTP
403/408/429/5xx, an empty body, and a page that is not the requested file)
`[build].download_retries` times (default 4) and give up connecting to a
server after `[build].download_timeout` seconds (default 30). Both settings
apply to `build`, `add`, `prefetch`, and kernel firmware downloads, which all
use the same downloader: `prefetch` checks, retries, and falls back exactly
like a build. A transfer
has no overall time limit, so a large archive on a slow line can finish; one
that stays below 1 KiB/s for 45 seconds is given up and retried. Sources and
mirrors must be `http://`, `https://`, or `ftp://` URLs (a redirect cannot lead
anywhere else), and Ctrl+C or a stop from the menu ends a running download
and its retry waits at once, in `build`, `add`, and `prefetch` alike. `add`
also stops like `build`: Ctrl+C ends the running package and leaves a
checkpoint, and it uses `distro.toml`'s optimization flags, so a later
`build --resume` does not rebuild what `add` built.

`build` and `add` also survive a broken mirror behind a redirector such as
`ftpmirror.gnu.org`, `download.gnome.org`, or `downloads.sourceforge.net`,
which sends each request to another mirror: a 404 or a file with the wrong
checksum from the mirror it picked is asked for again (up to
`download_retries` times), and every message names the mirror that answered.
A `ftpmirror.gnu.org` URL falls back to `ftp.gnu.org` last. When every URL of
a source failed, all of them are tried again after 30 seconds and once more
after 90 seconds before the package fails, so a short outage does not stop
the build (with `download_retries = 0` they are tried once).

### Parallel jobs and memory

Every package gets the job count as `MAKEFLAGS=-jN`, `NINJAJOBS`,
`CMAKE_BUILD_PARALLEL_LEVEL`, and `CARGO_BUILD_JOBS` (the last three unless
the package sets them itself), so ninja and Cargo builds stay within `--jobs`
too. Chroot steps also get `TESTSUITEFLAGS=-jN`, which the books set on
entering the chroot (section 7.4) for the autotest suites that ignore
`MAKEFLAGS`. With `--adaptive-jobs` (`[build].adaptive_jobs`) the count becomes an
upper limit: when a package starts, alfs-next takes the memory usable at that
moment, keeps `--memory-reserve` MiB (`[build].memory_reserve_mb`, default
2048) for the host, and runs only as many jobs as fit. The memory of one job
is the largest process of the package's previous build plus 10%; without one,
a package the book gives more than 2 GB of disk for (LLVM, Qt, WebKitGTK, ...)
counts as 2 GiB per job and any other as 512 MiB. The choice and its reason go
to the console (`[JOBS]`) and the package log. In the menu it is the
"Fit each package's jobs in memory" checkbox on Settings -> Build &
Optimization, with the reserve below it:

```text
[JOBS] blfs:llvm: -j5, limited by memory (12034 MiB available, 2048 MiB reserved, ~1986 MiB per job measured, 12 CPUs, at most 12)
```

### Build trees in RAM or on a fast disk

By default every package is extracted and built in the sources directory,
which is usually on the target. `--build-tree` (`[build].build_tree_placement`)
moves each package's tree elsewhere, so a slow or USB target only receives the
installed files and the compile runs on faster storage:

- `sources`: the sources directory (the default).
- `ram`: `/dev/shm` when the tree with 25% margin fits there and, with the
  memory of the package's jobs, in the memory usable after
  `--memory-reserve`; else the sources directory.
- `disk`: the fast disk directory `--build-tree-dir`
  (`[build].build_tree_dir`; an SSD or NVMe directory outside the target
  rootfs) when the tree fits in its free space; else the sources directory.
- `auto`: RAM when it fits, else the fast disk when a short benchmark at the
  start of the build shows it faster than the sources directory (it must take
  at most 80% of the time), else the sources directory.

The size of a tree is the size measured after the package's previous build
plus 10%, else the disk space the book gives, else 2 GiB. The tree keeps its
usual path in the sandbox (`/sources/<name>`, a bind of the RAM or fast disk
directory), so commands and resumed builds work unchanged; a tree in RAM also
counts against the memory that `--adaptive-jobs` divides among jobs. Trees
listed in `keep_build_trees` stay in the sources directory. A failed package
leaves its tree in place for resuming; the next package removes it. Each rootfs
has a tree directory of its own (`/dev/shm/alfs-next-<uid>/rootfs-<hash>`,
`<build_tree_dir>/alfs-next-trees/rootfs-<hash>`), so builds of different
rootfs paths never remove each other's trees. These directories are private
(mode 0700); one that is a symbolic link or belongs to another user stops the
build, and an explicit `disk` placement whose directory does not exist (an
unmounted disk) is an error. The choice
and its reason go to the console (`[TREE]`) and the package log. In the menu it
is the "Build tree placement" selector under Build Trees on Settings -> Build &
Optimization:

```text
[TREE] Storage benchmark: sources 24 MiB/s, 310 files/s (2.15 s); fast disk 331 MiB/s, 1882 files/s (0.23 s)
[TREE] blfs:libass: RAM (~38 MiB tree in RAM (7980 MiB free))
[TREE] blfs:llvm: fast disk (~5120 MiB tree and 23830 MiB for jobs exceed the 13600 MiB of memory left after the reserve; ~5120 MiB tree on the fast disk (140000 MiB free))
```

### Keep a build tree (for example the kernel)

A package's extracted source tree is deleted after it builds. To keep it, name
the package in `[build].keep_build_trees` or with `--keep-build-tree` (both
`build` and `add`; repeatable). An entry is a node ID (`lfs:ch-bootable-kernel`),
the ID without its book prefix, or the package name with or without its version
(`Linux-7.3.6` or `linux`), ignoring case:

```toml
[build]
keep_build_trees = ["linux"]
```

After a successful build the tree is moved to `/usr/src/<tree>` in the
target, for example `/usr/src/linux-6.18.1`, replacing a tree of the same
name kept earlier. The kernel's `/lib/modules/<version>/build` (and `source`)
link is repointed there, so out-of-tree modules such as the NVIDIA driver build
against the configured and compiled kernel tree. The kept tree is not part of
the package's file manifest or binary package, but it is part of the final
rootfs archive and disk image; a compiled kernel tree takes a few GB. Only
packages built in that run are kept: a package that a resumed build skips as
already completed keeps no tree, so rebuild it to get one. `--dry-run` shows a
`[DRY-RUN KEEP-TREE]` line for each kept tree, and entries that match no package
of the plan are reported as warnings.

## Prefetch sources before building

`prefetch` stages every source archive and patch referenced by a build plan
without running any package command. It verifies files already present in the
sources directory, restores checksum-valid entries from an optional local
source cache, and downloads the rest in parallel with the build's downloader
(the same URL schemes, content check, retries, mirror fallback, and rounds).
When several nodes name the same file, every checksum recorded for it must
match:

```sh
./build/alfs-builder prefetch --plan build-plan \
    --sources /mnt/lfs/sources --cache-dir /var/cache/alfs/prefetched -j 8
```

`-p,--plan` selects the build-plan directory, `-s,--sources` the directory that
receives the artifacts (default `/mnt/lfs/sources`), and `-j,--jobs` the worker
count, which is clamped to `1`–`16`. `prefetch --cache-dir` names the
prefetched source cache (`[build].source_cache_dir`), which `build` and `add`
call `--source-cache-dir`; their `--cache-dir` is the separate download cache
`[build].cache_dir`. Pass `--verify-only` to check the sources
directory and cache offline; no network transfer is attempted and any missing
or checksum-invalid artifact fails the run. It still repairs the sources
directory: a checksum-invalid artifact there is deleted, and restored when the
cache holds a valid copy. The final line summarizes the run:

```
[PREFETCH] Total: 412, Valid: 390, Cache: 6, Downloaded: 16, Failed: 0
```

Any failure exits with status `1` and lists the affected filenames on stderr.
The command reads `distro.toml` when it exists, so `[build].source_cache_dir`
and `[mirrors]` provide defaults that the CLI flags override.

`[build].source_cache_dir` is an optional host directory of prefetched source
files, comparable to `jhalfs`' `SRC_ARCHIVE` (`--cache-dir` of `prefetch` and
`--source-cache-dir` of `build` and `add` override it; `build` also takes it
without a `distro.toml`). It is checked before any network
download by `prefetch`, `build`, and `add`, and entries are copied into the
sources directory only after their checksum succeeds. The optional `[mirrors]`
table rewrites URL prefixes before downloading, tries mirrors first, and falls
back to the original upstream URL automatically when a mirror transfer or its
checksum verification fails. The longest matching key wins, and a key mapped to
itself leaves the URL unchanged. A zero-byte file is never accepted: an empty
download (such as an HTTP 200 with an empty body) counts as a failed transfer
and moves on to the next URL, an empty or checksum-invalid file already in the
sources directory is deleted and fetched again (when it has a download URL),
and when no URL gives a usable file the package fails with each URL's reason
in its log. `build` also checks what a download contains: a file named like
an archive (`.tar.xz`, `.tar.gz`, `.tar.bz2`, `.tar.zst`, `.tgz`, `.tar`,
`.zip`) must start with an xz, gzip, bzip2, zstd, zip, or tar signature, and
any other file (a patch, for example) is refused when the server says it is
`text/html` or it starts like an HTML page (after a byte-order mark, an XML
declaration, or comments). Such a body is a failed transfer like an empty one;
an HTML page is retried with a browser User-Agent first:

```toml
[build]
source_cache_dir = "/var/cache/alfs/prefetched"

[mirrors]
"https://ftp.gnu.org/gnu/" = "https://mirror.example.com/gnu/"
"https://www.kernel.org/pub/" = "https://www.kernel.org/pub/"
```

`prefetch` and `build` both apply these settings, so a plan can be staged on a
machine with network access and built later from the local cache only.

Use `--output` to choose another `.tar.zst` artifact path. The archive includes
an `ALFS-BUILD.json` manifest with the profile and source-book revisions. To
print commands without executing them, use `--dry-run`; dry runs do not create
an artifact or change resume state. Package test suites are skipped by default.
Set `[build].test_level` to `"none"`, `"critical"`, or `"all"`; the same values
are accepted by `--test-level`, while `--tests` remains shorthand for `all`.
The `critical` level runs tests only for core LFS/MLFS toolchain packages
(glibc, binutils, GCC, GMP, MPFR, and MPC), excluding pass-1/pass-2 cross-tools.
With `"none"` a package's own test suite is not even built: `meson setup`
gets the package's test options turned off (`tests`, `installed_tests`,
`build-tests`, `install-tests`, `build-testsuite` and their `_` spellings, read
from its `meson_options.txt` or `meson.options`; `-D<name>=false`, or
`disabled` for a feature option), unless the book's command sets the option
itself, and a configuring `cmake` call gets `-DBUILD_TESTING=OFF`. The package
log lists the meson options it turned off. This saves build time, keeps
installed tests out of `/usr/libexec/installed-tests`, and avoids failures in
test code nobody runs. Other levels build exactly what the book's commands
build.
Build command output is captured in
`logs/packages/<node-id>.log`; by default the terminal shows concise status
lines and the final 40 log lines on failure. Pass `--verbose` to also stream
full command output to the terminal. Dry runs do not create package log files
or log directories.

While `build` (or `add`) runs on a terminal, a status line stays at the bottom
of the screen and is redrawn every second: a bar of finished plan nodes,
`done/total`, the current package and its step (`configure 2/5`, or the
number of steps it runs in one session), the elapsed time, and the estimated
time left. The estimate prices the remaining nodes' SBU with the measured
Binutils pass 1 time (from this run or the resume checkpoint) and, until that
exists, with the time per SBU the packages built so far took. Other output
scrolls above the line, and package logs are unaffected. With `--verbose`, or
when standard output is not a terminal (a pipe or a file), alfs-next prints one
plain `[PROGRESS] 12/340 blfs:gtk4 | 1:02:03 | ETA ~1:20:00` line when each
package starts instead:

Rootless chroot ownership changes are recorded in `logs/ownership-map.tsv` and
applied to the final tar headers, including numeric UID/GID and account names
from the target rootfs. Files without recorded ownership changes are archived
as `root:root`; `/sources` and `/tmp` ownership entries are excluded.

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --dry-run
```

Use `--del-la-files` to remove obsolete `.la` files from `/usr/lib` and
`/usr/local/lib` after each successful chroot package build. `ImageMagick`
subdirectories are excluded from cleanup.

Use `--strip` (or `[build].strip = true`) to strip debug symbols from static
libraries, shared libraries, and executable files after all packages finish.
Every file is copied and stripped beside its target before being atomically
replaced, so active files are not modified in place. Files `strip` does not
understand, such as glibc's `libm.a` and `libc.so` GNU ld scripts, are left
as they are. Like the LFS book, the dynamic loader, `libc.so.6`,
`libthread_db`, `libquadmath`, `libstdc++`, `libitm`, and `libatomic` keep
their symbol tables (`--strip-debug` only) so debuggers and Valgrind keep
working. The package manifests are updated with the stripped files' sizes and
SHA-256 digests, so `remove` and rebuilds still delete them.
If `strip` is not installed inside the target system, the build warns and
continues without stripping.

Per-package file tracking is enabled by default (`[build].track_files = true`;
pass `--no-track-files` to disable). Every chroot package gets a manifest in
`<rootfs>/var/lib/alfs/manifests/<node-id>.json`, next to `installed.json`, so
the file lists travel with the system (archive, image, or the booted system
itself). A manifest records permissions, ownership (from
`logs/ownership-map.tsv` for a staged tree, the real owners on a live system),
symlink targets, and SHA-256 digests. Manifests from older releases in
`logs/manifests/` are still read and are moved into the target the next time
`build`, `add`, or `remove` changes it.

Build tool caches in root's home (`/root/.cargo` with the crates `cargo`
downloads, `/root/.cache` with g-ir-scanner's and pip's caches, `/root/.npm`,
`/root/go`) are kept in the rootfs for later builds but belong to no package:
manifests leave them out, and older manifests that still list them are read
without them, so `remove` never deletes a shared cache and no file conflict is
reported for it. Root's own startup files such as `/root/.bashrc` are tracked.

`[build].track_method` (or `--track-method` for `build` and `add`) chooses how
the installed files are found:

- `overlay`: the package's chroot steps run on an overlay of the rootfs; every
  write lands in an upper layer under `<rootfs>/var/lib/alfs/overlay/<node-id>/`
  instead of the rootfs. When the package succeeds the upper layer is merged
  into the rootfs (files replace their old versions by atomic rename, deletions
  and replaced directories are applied, modes, owners, times, hard links, and
  extended attributes are kept) and exactly the merged paths form the manifest.
  Nothing else that changes the rootfs meanwhile, such as logs written by the
  running system, can end up in a manifest, and a failed package leaves the
  rootfs untouched until it is retried. Separately mounted system trees below
  the rootfs (`/boot`, `/var`, `/usr`, ...) get overlays of their own. A merge
  is journaled, so an interrupted one is finished on the next run. This needs
  bubblewrap 0.10 or newer and, for rootless staged builds, Linux 5.11 or
  newer.
- `snapshot`: the rootfs is walked before and after the package and compared
  (size, mode, mtime, and inode change time, so a file reinstalled with its old
  mtime by `install -p` or `cp -a` is still seen), skipping `/sources`, `/tmp`, `/proc`, `/sys`, `/dev`, `/run`, and
  `/var/lib/alfs` (on a live system see below).
- `auto` (default): checks once per run whether overlays work (the result is
  printed, details in `logs/overlay-probe.log`) and falls back to snapshots
  otherwise. A package resumed in the middle keeps the method it started with.

A full `[REBUILD]` keeps the previous install in place while the new version
builds, so rebuilding a tool the build itself uses (bash, make, gcc on a live
system) works, and a failed rebuild leaves the old version installed. Once the
new version is installed, files the previous manifest lists but the new one
does not are removed (preserving paths still owned by other packages). With
file tracking off, files of the previous install are kept. `[WARN] File
conflict` diagnostics are emitted to `stderr` if a package overwrites a file
tracked by another package:

```sh
./build/alfs-builder files <node_id> --rootfs /mnt/lfs [--json]
./build/alfs-builder owner <path> --rootfs /mnt/lfs
```

To also export per-package binary archives (`tar.zst`, `deb`, or `pacman`)
during `build` or afterward from saved manifests, set `[build].package_format`
(`"none"`, `"tar.zst"`, `"deb"`, or `"pacman"`) and `[build].package_dir`
(default `"./packages"`), pass `--package-format` / `--package-dir` to `build`,
or run `pack`:

```sh
./build/alfs-builder pack --plan build-plan --rootfs /mnt/lfs --logs ./logs --format deb --out ./packages
```

To add custom packages alongside book packages, set `[books].custom_file` in
`distro.toml` to a TOML file containing `[[package]]` entries (`id`, `commands`,
and optional `name`, `version`, `context`, `menu_path`, `required`,
`recommended`, `optional`, and `[[package.artifacts]]`), which are loaded as
`custom:<id>`.

### Extra BLFS pages (overlay)

Packages that the BLFS book does not have can be written as BLFS pages and
added with `[books].blfs_overlay`, a list of directories laid out like
`blfs-xml`:

```toml
[books]
blfs_overlay = ["../my-blfs-pages"]
```

```text
my-blfs-pages/
  packages.ent                          <!ENTITY qbittorrent-version "5.2.3">
  xsoft/other/qbittorrent.xml           <sect1 id="qbittorrent"> ...
  networking/netlibs/libtorrent-rasterbar.xml
```

The pages are loaded with the BLFS book, as `blfs:<id>`:

- Versions come from the overlay's `.ent` files (they win over the book's
  values, and a later overlay wins over an earlier one) and from each page's
  own DOCTYPE entities. A DOCTYPE that names the book's `general.ent` with a
  relative path that does not exist in the overlay is fine: the book's
  entities are already loaded.
- A page whose `id` is already in the book replaces the book's page; `plan`
  warns about it. A second overlay page with the same `id` is ignored, with a
  warning.
- `<xref linkend>` dependencies work in both directions between the book and
  the overlay.
- The menu shows a page under the book's chapter for its directory
  (`xsoft/other` is "X Software > Other X-based Programs"); a directory the
  book does not have becomes `Overlay > <directories>`.
- Book placeholders such as `<username>` are filled as in the book.

Editing an overlay page makes a saved plan stale, like a change of
`distro.toml`. The menu sets the list under Settings -> Profile & Books (comma
separated); the pages are read the next time the books are loaded.

The `[build]` optimization settings provide `optimize_preset = "none"`,
`"safe"`, `"native"`, or `"custom"`. The safe preset uses `-O2 -pipe`; native
uses `-O3 -pipe -march=native`; custom reads `cflags`, `cxxflags`, `ldflags`,
and `rustflags`. Flags apply only to eligible chroot packages, never to
Chapter 5–6 host-cross toolchain nodes. Packages listed in
[`rules/opt_blacklist.toml`](./rules/opt_blacklist.toml)
retain upstream defaults. The selected flags are included in eligible package
hashes, so `--resume` rebuilds affected packages when they change. Override the
blacklist file for both `build` and `status` with `--opt-blacklist`.

Use `--verbose` to stream package command output while still writing it to the
per-package log:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --verbose
```

Plans include the selected LFS or MLFS book's Chapter 4 directory and
host-cross environment setup. A build runs the embedded host requirements
check first and applies the directory setup. Immediately before each
non-skipped package executes, its missing sources are restored from the
checked cache or downloaded and checked against the checksum the book gives
(SHA-256 or MD5); multiple missing artifacts for one package can download
concurrently (up to four at a time). Some sources have no checksum in the
book: most BLFS patches, the Python modules, `certdata.txt` (which always
tracks the latest revision), and pages that list none. Such a file is
accepted when it is not empty and does not look like an HTML error page, so
its content is unverified; each one prints a `[WARN] No checksum is recorded
for ...` line (and a `warning` message event) when it is downloaded, naming
the URL when that was plain `http://` or `ftp://`, also after a redirect.
Downloads go through HTTPS, HTTP, or FTP, as the book gives them; a file
with a checksum is safe over any of them, since a changed file fails the
check. This
just-in-time preparation happens before entering the network-isolated sandbox,
and unchanged packages skipped by `--resume` do not fetch or copy artifacts.
Grouped pages (Xorg libraries, applications, fonts, ...) download their
tarballs with `wget` in their "Downloading" section; inside the network-less
sandbox that command is replaced by one that links the already verified
artifacts into the page's download directory (for example `/sources/lib`).
Single-package source archives (tar in any compression, or zip) are extracted
into the sources directory; package commands explicitly enter the extracted
directory and return to `sources/` before successful cleanup. An archive
without a single top directory, such as `docbook-xml-4.5.zip`, is extracted
into a directory named after it (`sources/docbook-xml-4.5`), as the book's
note on unzipping asks. A failed package keeps its extracted
tree for inspection. When a package lists multiple source archives,
the executor prefers the non-patch archive whose filename or extracted-name
stem matches the package XML ID or normalized package name rather than always
choosing the first archive entry.

Chroot steps mount `/proc`, `/dev`, read-only `/sys`, `/tmp`, `/run`, and
`/dev/shm`. Before the first chroot package, the build applies the book's
Chapter 7 FHS directories and essential files, including `/etc/passwd` with
`tester`, `/etc/group`, `/etc/mtab`, and `/var/log/*`. Chroot steps source
readable `/etc/profile.d/*.sh` files so add-on environment setup such as
`xorg-env` persists across packages; host-cross-toolchain (`HostCrossUser`)
steps do not source host profile scripts. The BLFS PATH helpers
`pathremove`, `pathprepend`, and `pathappend` (from the book's Bash Shell
Startup Files page) are defined first, because BLFS `profile.d` scripts use
them: `rustc.sh` puts `/opt/rustc/bin` on `PATH` with `pathprepend`, so later
packages find `cargo`. After the `profile.d` scripts the locale variables
(`LANG`, `LANGUAGE`, `LC_*`) are unset again, so builds keep running in the C
locale although the book's `i18n.sh` sets the configured locale for login
shells.

When the plan has any package beyond the base system and the BLFS book is
loaded, the book's "The Bash Shell Startup Files" page
(`blfs:postlfs-config-profile`) is scheduled right after the base system: it
writes `/etc/profile` (with the PATH helpers), `/etc/bashrc`, the
`profile.d` basics (`extrapaths.sh`, `readline.sh`, `umask.sh`, `i18n.sh`),
`/etc/dircolors`, and root's `~/.bash_profile`, `~/.profile`, `~/.bashrc`,
and `~/.bash_logout`. The other packages are only ordered after it: it is not
in their `resolved_dependencies`, so running it (also in an existing build
resumed with a new plan) rebuilds nothing.

Use `--save-temp-system` (or `[build].save_temp_system = true`) to archive the
rootfs immediately after Chapter 7 setup and before the first chroot package.
The default path is `./alfs-temp-system.tar.zst`; override it with
`--temp-system-output` or `[build].temp_system_output`. This snapshot uses the
normal rootfs exporter (including `ALFS-BUILD.json` and ownership mapping,
excluding `/sources`) and its checkpoint marker prevents regeneration on
subsequent `--resume` runs.

Before `ch-bootable-kernel`, the build creates missing Chapters 9–10
configuration files: `/etc/hostname`, `/etc/hosts`, `/etc/locale.conf`,
`/etc/vconsole.conf`, `/etc/os-release`, `/etc/lsb-release`, `/etc/profile`,
`/etc/shells`, `/etc/inputrc`, `/etc/fstab`, and `/etc/localtime` (when the
configured zoneinfo file exists). After `make mrproper`, it copies a configured
`kernel_config` to the kernel tree's `.config` and runs `make olddefconfig`;
without a configured file, it runs `make defconfig`. With
`[system].kernel_package_options` it then applies the kernel options of the
planned packages (see "Kernel options the packages ask for").

When a kernel `.config` is configured (or present in the build), the build
automatically detects `CONFIG_EXTRA_FIRMWARE` and
`CONFIG_EXTRA_FIRMWARE_DIR` before `ch-bootable-kernel` and stages the declared
blobs into the rootfs on the host (never inside the network-isolated sandbox).
Blobs come from one revision of the official upstream repositories:
`intel-ucode/...` blobs from Intel’s microcode repository at
`https://raw.githubusercontent.com/intel/Intel-Linux-Processor-Microcode-Data-Files/<revision>/<rel_path>`,
all other blobs from
`https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/<rel_path>?h=<tag>`
(`?id=<commit>` for a commit), falling back to
`https://gitlab.com/kernel-firmware/linux-firmware/-/raw/<revision>/<rel_path>`.
By default each build uses the newest release, which it looks up with
`git ls-remote` (linux-firmware tags are `YYYYMMDD`, Intel's
`microcode-YYYYMMDD`) and prints, for example
`[FIRMWARE] linux-firmware newest release 20261124`. `[firmware]` in
`distro.toml` picks another revision: a tag pins that release, a branch such as
`main` is resolved to its newest commit at each build (and its files are
cached and checked per commit), and a full commit hash is used as written.
`alfs-builder menu` sets both under Settings -> Kernel & Storage -> Kernel
Firmware, where Enter lists the releases and branches of the repository, like
the book revision picker. Offline, the build uses the newest release already
in the cache, or the built-in `20261124` / `microcode-20261110`, and a
configured revision as written. `[firmware.sha256]` can give the SHA-256 a
file must have:

```toml
[firmware]
revision = "20250101"                        # pin a linux-firmware release
intel_microcode_revision = "main"            # follow Intel's main branch

[firmware.sha256]
"amd-ucode/microcode_amd_fam19h.bin" = "<64 hexadecimal digits>"
```

With a source cache, downloads are kept under
`<source_cache_dir>/firmware/<tag or commit>/<rel_path>` (atomic temp-file plus rename
writes, refusing zero-byte downloads), and the SHA-256 of each file is
recorded in the `SHA256SUMS` file of that directory at its first download.
Later a cached copy that differs from that digest (or from
`[firmware.sha256]`, which wins) is fetched again, and a download that
differs stops the build: a release tag or commit does not change, so the file
is not the one it should be. Without a source cache only `[firmware.sha256]` can be
checked. Verified blobs are copied into the target rootfs with mode `0644`
(mapping `/lib/firmware` to `usr/lib/firmware` when `lib -> usr/lib`), a
staged copy that differs from the verified file is replaced, and dry runs log
`[DRY-RUN FIRMWARE] Would ensure ...` without downloading or writing files. If
a blob cannot be fetched from any upstream, the build fails with the attempted
URLs; clear `CONFIG_EXTRA_FIRMWARE` in the kernel `.config` when the blob is
not redistributable.

Use `--resume` to checkpoint a successful host requirements check, completed
Chapter 4 setup, Chapter 7 chroot setup, Chapters 9–10 system configuration,
and each package's SHA-256, status, test-suite setting, and grouped-recipe
subpackages in `logs/build-state.json`. Re-generated plans can reuse unchanged
packages regardless of their ordinal position. Changed packages are rebuilt;
by default, their dependent packages are also rebuilt transitively. Use
`--no-cascade` to rebuild only changed packages. Within grouped recipes,
unchanged completed subpackages before the first changed or failed subpackage
are skipped, while that subpackage and subsequent ones run again. Global
rootfs, sources directory, profile, target architecture, and init-system
settings must still match:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --resume
```

To stop cleanly before a specific package and continue later, pass
`--break-at <node_id>`. All earlier package progress is checkpointed; the
selected package is not run and the final rootfs archive is not exported until
a later `--resume` build without `--break-at`:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --break-at lfs:ch-system-gcc
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --resume
```

A running build can also be stopped from outside. `SIGINT` (Ctrl-C) stops it
safely: the package being built is interrupted and recorded as failed, the
checkpoint is saved, and the build exits with code 1; a later `--resume`
builds that package again (an interrupted `allow_failure` step counts as
failed too). `kill -INT` sent only to the `alfs-builder` process works the
same way: it ends the package's sandbox itself. A second `SIGINT` terminates at once. `SIGUSR1`
lets the current package finish and stops before the next one, like
`--break-at` (exit code 0):

```sh
kill -USR1 <pid of alfs-builder build>
```

Inspect the saved progress and preview the actions a resumed build would take
without changing the root filesystem or checkpoint:

```sh
./build/alfs-builder status --plan build-plan --rootfs /mnt/lfs --logs ./logs
```

`status` reads `distro.toml` when it exists to apply the configured default for
package tests. Use `--config` to choose another config file, `--test-level` (or
the `--tests` shorthand) to select tests for the preview, `--no-cascade` to omit transitive dependent
rebuilds, and `--verbose` to list skipped nodes as well as nodes that will
build or rebuild. `--plan`, `--rootfs`, and `--logs` select the plan directory,
target rootfs, and checkpoint directory respectively. The report includes the
plan's total estimated SBU and the remaining estimate for nodes that will build
or rebuild, as well as total and remaining estimated installed disk space.

## Inspect, add, and remove installed packages

Every package node completed by `build` or `add` is recorded in the target
system at `/var/lib/alfs/installed.json`. The database travels with
`alfs-rootfs.tar.zst` and generated disk images, and stores each node ID, name,
version, source book, build hash, install time, and whether it was explicitly
requested. Inspect the formatted list, print raw JSON, or show only explicit
add-on selections with:

```sh
./build/alfs-builder installed --rootfs /mnt/lfs
./build/alfs-builder installed --rootfs /mnt/lfs --json
./build/alfs-builder installed --rootfs /mnt/lfs --explicit-only
```

After the books move to a new release (`fetch --update` or a new
`[books]` revision), `installed --upgradable` lists the installed packages the
current book checkouts have a newer version of, with the recorded and the book
version side by side (`--json` for a machine-readable list). Versions compare
component by component (`1.2.10` is newer than `1.2.9`, `1.0rc1` older than
`1.0`); packages without a recorded version or no longer in the books are left
out. `--selected` limits the check to the configured `[selection]` and its
dependencies, and `--plan <dir>` compares with a saved build plan's packages
instead of the books:

```sh
./build/alfs-builder installed --rootfs /mnt/lfs --upgradable --config distro.toml
./build/alfs-builder installed --rootfs /mnt/lfs --upgradable --selected
./build/alfs-builder installed --rootfs /mnt/lfs --upgradable --plan build-plan
```

Use `add` to resolve and install additional BLFS, GLFS, SLFS, or custom package
IDs on top of an existing rootfs. It reuses explicitly installed packages as
dependency roots, skips packages already present in the installed database,
and records newly requested packages as explicit while recording their
dependencies as implicit. By default it does not regenerate the full rootfs
archive; pass `--output` to export one, or `--no-export` to suppress export
even when an output path is supplied. `--reinstall` rebuilds the named packages
even when they are already installed (a named group rebuilds its members); their
installed dependencies and the other add-ons stay as they are, and missing
dependencies are installed as usual. `--reinstall-all` rebuilds every installed
package of the resolved add-on plan instead: that plan holds every package
recorded as explicitly installed, not only the ones named, together with their
BLFS/GLFS/SLFS dependencies, so `add --reinstall-all blfs:ffmpeg` on a system
with many add-ons rebuilds all of them (the LFS/MLFS base system is never
rebuilt). The two flags exclude each other.

```sh
./build/alfs-builder add blfs:ffmpeg --config distro.toml --rootfs /mnt/lfs
./build/alfs-builder add glfs:mangohud --config distro.toml --rootfs /mnt/lfs \
  --logs ./logs --no-export
```

A system built by hand (following the books without alfs-next) has no
installed database yet. `add --register` records the packages it already has
instead of building them, so `installed`, `installed --upgradable`, and later
`add` runs know about them: it resolves the named packages like `add` does,
lists each one with the version it will record, and asks before writing
`installed.json` (`--yes` records without asking, `--dry-run` only lists). The
version is taken from the target's `/usr/share/doc/<name>-<version>`
directory when the package installed one, otherwise the book's version is
used and marked as not found on the target. Named packages are recorded as
explicit and their dependencies as implicit; `--no-deps` records only the named
ones, and `--base` also records the LFS/MLFS base-system packages (it works
without package IDs too). Registered packages have no file manifests, so
`remove` cannot uninstall them:

```sh
./build/alfs-builder add --register --base --config distro.toml --rootfs /mnt/lfs
./build/alfs-builder add --register blfs:xorg-server blfs:firefox --rootfs /mnt/lfs
```

Remove packages with `remove`. It uses the per-package file manifests in
`<rootfs>/var/lib/alfs/manifests/` (and legacy ones in `logs/manifests/`), so
file tracking must have been enabled when the packages were installed. Files still listed by another package's manifest, files the
package only modified (for example `/etc/shells`), and files changed after
installation are kept. Removal is refused while other installed packages still
need a package (build-time or runtime dependency); `--recursive` removes those
dependents too, `--autoremove` also removes implicitly installed dependencies
nothing needs any longer, `--dry-run` only reports, and `--force` overrides the
safety checks. Removed packages are dropped from `installed.json` and from the
resume checkpoint, so `add` or `build --resume` installs them again later:

```sh
./build/alfs-builder remove blfs:xterm --rootfs /mnt/lfs --logs ./logs --dry-run
./build/alfs-builder remove blfs:xterm --rootfs /mnt/lfs --logs ./logs --autoremove
```

### Staged target versus the running system

alfs-next works on two kinds of targets, and every command that changes one
says which it means:

- **Staged** (default, `--rootfs /mnt/lfs`): a target tree on the build host.
  `build` always creates one; `add` and `remove` can extend or shrink it later.
  Everything runs rootless in a user namespace, ownership is recorded in
  `logs/ownership-map.tsv` and applied when the archive or image is made. Using
  the host's `/` as a staged target is refused.
- **Live** (`add --live`, `remove --live`, as root): the running system itself,
  for example the finished LFS after it has been booted. Only add-on packages
  can be installed (no base setup, no cross-toolchain steps, no archive export,
  `--strip` is ignored). The sandbox keeps the real root user (no user
  namespace, so `chown` to system accounts really happens), has no network, and
  hides the live `/tmp` and `/run`. Build trees live in
  `/var/tmp/alfs-sources`, mounted at `/sources` inside the sandbox, so the
  system's own `/sources` is never touched. With overlay tracking only the
  package's own writes are recorded anyway; with snapshot tracking the walk
  also skips `/home`, `/root`, `/media`, `/mnt`, `/lost+found`, and
  `/var/tmp`, and records only directories below `/var/log`, `/var/cache`,
  `/var/spool`, and `/var/mail`, so files other programs write while a package
  builds are not attributed to it. The system needs the book checkouts; the
  bundled `bwrap` comes with alfs-next (a system one only with
  `-DALFS_BUNDLED_BWRAP=OFF`).

`add` refuses a target that is neither an alfs-next system
(`var/lib/alfs/installed.json`) nor any installed system (`etc/passwd`) instead
of starting a fresh bootstrap there; a hand-built system without the database
is accepted with a warning. `build`, `add`, and `remove` take an exclusive lock
(`<rootfs>/var/lib/alfs/lock`), so two runs can never change the same target
at the same time.

```sh
sudo ./build/alfs-builder add blfs:htop --config distro.toml --live
sudo ./build/alfs-builder remove blfs:htop --live --dry-run
```

Generate an actual-versus-estimated build report from the same checkpoint:

```sh
./build/alfs-builder report --plan build-plan --rootfs /mnt/lfs --logs ./logs
```

The report uses the recorded duration of the first completed LFS or MLFS
`ch-tools-binutils-pass1` node as its measured 1 SBU baseline, then compares
estimated and actual SBU and rootfs disk deltas. It also lists the ten slowest
measured packages. Use `--all` to include every package in execution order;
`--plan`, `--rootfs`, and `--logs` choose the plan, target rootfs, and checkpoint
directory. Older checkpoints without timing or disk-delta fields remain
readable, but those actual measurements are shown as unavailable.

Every built package also records its peak memory: the largest resident set
size (`ru_maxrss`) of any process its commands ran, measured by reaping the
whole sandbox process tree. It is the biggest single process (for example one
`cc1plus` or linker), not the sum of parallel `make -j` jobs. The value is
stored as `peak_rss_kb` in `logs/build-state.json` (schema v8; v7 checkpoints
from earlier releases are still read and simply have no value), appended to
the package's log, and shown on its `[OK]` line. The report prints the largest
peak memory and its package, adds it to the slowest-packages list, and shows a
`Peak Mem` column with `--all`.

The `[image]` table configures the image output path and format (`raw` or
`qcow2`), boot mode (`hybrid`, `uefi`, or `bios`), disk size (`auto`, e.g.
`4G` or `8192M`), ESP size in MiB, initramfs generation, and kernel command
line. The `image` command stages the built rootfs without `sources/` or `tmp/`,
creates a GPT disk image, and applies recorded target ownership without host
root privileges:

```sh
./build/alfs-builder image --plan build-plan --rootfs /mnt/lfs --logs ./logs \
    --output ./alfs-disk.img --boot hybrid --dry-run
```

Use `--format`, `--boot`, `--size`, `--esp-size`, `--cmdline`, and
`--no-initramfs` to override `[image]`; `--dry-run` prints the planned GPT
layout without writing disk or rootfs data.

The rootfs is staged like `deploy` copies it: modes (set-user-ID programs, the
sticky `/tmp`), hard links, symbolic links, times, and extended attributes are
kept, and `/tmp` is created empty. A rootless build owns every staged file
itself, so after `mkfs.ext4 -d` one `debugfs` run gives each inode of the root
file system its owner: the one recorded in `logs/ownership-map.tsv`, or root
(0:0) for everything else. The image is written under a temporary name next to
`--output` and renamed into place only when it is complete, so a failed build
leaves an existing image untouched.

When the rootfs has no `dracut` or `mkinitfs`, alfs-next builds a small
initramfs itself: busybox (or `sh`, `mount`, `switch_root`, `blkid`, and
`sleep` from the rootfs), only the shared libraries those programs load (read
from their ELF headers), the storage and file-system modules, and an `init`
that mounts `/proc`, `/sys`, and `/dev`, waits up to 30 seconds for the root
partition (USB disks appear late), and switches to it. Missing programs stop
the image with an error instead of producing an initramfs that cannot boot.

alfs-next writes the partition table and the EFI system partition itself: the
protective MBR and the primary and backup GPT (with their CRC32 checksums), and
a FAT32 file system with long file names holding `EFI/BOOT/BOOTX64.EFI` (or
`BOOTAA64.EFI`), `EFI/BOOT/grub.cfg`, the kernel, and the initramfs. `sfdisk`,
`mkfs.vfat`, and mtools are therefore not needed; only the ext4 root file
system still uses e2fsprogs (`mkfs.ext4 -d` and `debugfs`). FAT32 needs at
least 65525 clusters, so the ESP must be at least 33 MiB (`--esp-size 33`).
The volume serial number and all GUIDs are derived from the output path and
the distribution name, so rebuilding the same image gives the same IDs.
`blkid -p -O <ESP offset> image` or `fsck.fat` can check the result.
For BIOS boot alfs-next also embeds GRUB itself: `grub-mkimage` builds
`core.img`, which goes into the BIOS boot partition, and `boot.img` goes into
the MBR boot code, as `grub-bios-setup` would do (without Reed-Solomon codes,
like `grub-install --no-rs-codes`). `grub-bios-setup` and `grub-install` are
not used, because they probe the host device of their directories, which fails
for images on tmpfs.

### Deploy onto a slow target (USB stick, old disk)

Building directly on a USB stick or an old disk is slow, and every compile and
`make install` wears the device. Build the staged rootfs on fast local storage
instead (`--rootfs` on an SSD, with the build trees in RAM or on a fast disk,
see "Build trees in RAM or on a fast disk"), then copy only the finished
system onto the mounted target partition with `deploy`:

```sh
sudo mount /dev/sdX2 /mnt/usb
./build/alfs-builder deploy --rootfs /mnt/lfs --to /mnt/usb --dry-run
sudo ./build/alfs-builder deploy --rootfs /mnt/lfs --to /mnt/usb
```

`deploy` walks the rootfs in sorted path order, so the device gets
sequential writes, and writes a file only when its size or modification time
differs from the target's copy; for an unchanged file at most its owner, mode,
or time is corrected. Running it again after `add` or a resumed build
therefore writes only what changed (`--delete` also removes files the rootfs
no longer has, for example after `remove`). Changed files go through a
temporary file renamed over the old one, hard links stay hard links, and the
target file system is flushed (`syncfs`) before `deploy` ends, so the stick
can be unmounted right away. The owners recorded while building
(`logs/ownership-map.tsv`, `--logs`) are applied, everything else belongs to
root, which is why `deploy` needs root unless `--dry-run` is given. The mode
is set again after every owner change, so set-user-ID programs (`sudo`,
`passwd`) keep their bits, and extended attributes such as the file
capabilities of `ping` are copied after it. A rootfs directory `deploy`
cannot read stops it with an error rather than being treated as empty (which
`--delete` would turn into deleting the target's copy). It leaves
out `sources/`, the contents of `/tmp`, and alfs-next's lock and overlay
journal; `/var/lib/alfs` comes along, so `add --live` works on the booted
target. It refuses `/`, a target inside or around the rootfs, a target that is
not a mount point (a forgotten or failed `mount` would otherwise fill the
build host's disk; `--allow-unmounted` deploys into a plain directory), and a
non-empty directory without a system (`etc/passwd`) unless `--force` is given.
Removals never cross a mount point: `--delete` cleans only the target's own
file system, so a file system mounted below it (an ESP at `/boot/efi`, a
separate `/home`, a bind-mounted `/dev`) is only written to and listed as left
alone, and an extra entry that holds a mount point is kept. A target entry of
another type than the rootfs's that is or holds a mount point stops `deploy`
with an error instead of being removed. In the
menu it is on the Commands tab; run it there with `--dry-run` and use the shown
command line with `sudo` for the real copy.

Build execution changes the target root filesystem and writes the output
archive. Review the plan and commands before running it. The archive is
intended to be extracted as root onto the installation mount point; it excludes
the build `sources` directory.

## Machine-readable events (`--events`)

`alfs-builder --events <path|fd:N> <command> ...` writes JSON Lines while the
command runs: one JSON object per line, never interleaved. Give the option
before the subcommand. A path is created or appended to; `fd:N` writes to an
inherited descriptor (the menu passes a pipe as `fd:3`). If the reader goes
away, events are dropped and the command continues. An unusable target is a
fatal error (exit code 1).

Every event has these fields:

| Field | Meaning |
| --- | --- |
| `v` | Schema version, currently `1`; raised only for incompatible changes |
| `event` | Event type (below) |
| `time_ms` | Unix time in milliseconds |

| `event` | Fields | Written |
| --- | --- | --- |
| `started` | `command`, `argv` (the full argument vector), `pid` | Before the command runs |
| `message` | `level` (`info`, `warning`, `error`), `text` | For messages meant for the user; a fatal error is an `error` message |
| `step` | `id` (stable within the command), `label`, `status` (`running`, `ok`, `warning`, `failed`, `skipped`), `detail` | When a unit of work changes state; `doctor` writes one per host check (`<feature>/<label>`) and an always-`ok` one per hardware item (`hardware/cpu`, `hardware/memory`, `hardware/<path>`), `fetch` one per book (`book/<NAME>`), `check` one for the script (`host-requirements/<BOOK>`), `plan` one per phase (`fetch`, `books`, `resolve`, `host-setup`, `write`), and `image` one per phase (`stage`, `initramfs`, `partitions`, `filesystem`, `bootloader`, `qcow2`; not in a dry run) |
| `progress` | `done`, `total`, `node_id`, `step`, `elapsed_seconds`, optional `eta_seconds` | Units done out of the total: `fetch` counts books (`step` `fetch`, `node_id` the book); `prefetch` counts artifacts (`node_id` the file, `step` `prefetch`, or `failed` when it could not be provided); `pack` counts packages (`step` `pack`); `build` writes its progress (packages, current step, SBU-based ETA) when a package starts or ends and when its step changes |
| `summary` | `title`, `items` (array of `label`/`value` objects), `warnings` (array of strings) | Once, near the end, with the result of the command; `plan` writes its totals and warnings, `prefetch` its counts (also when artifacts failed, as warnings), `image` the output, boot mode, size, and file size, `pack` the package count, directory, and total size, `installed` one item per package (`Target` first), `files` the counts and size, `owner` one item per owning package, `remove` the packages, dependents, orphans, and count (title `Removal preview` with `--dry-run`, warnings for forced blockers), and `add` the packages to build or record with their versions |
| `build_status` | `report`: `distro_name`, `profile`, `target_arch`, `init_system`, `checkpoint_exists`, `host_requirements_passed`, `bootstrap_completed`, `chroot_setup_completed`, `system_config_completed`, `total`, `skip_count`, `build_count`, `rebuild_count`, `total_estimated_sbu`, `remaining_estimated_sbu`, `total_estimated_disk_mb`, `remaining_estimated_disk_mb`, `next_node` (empty when nothing is left), `nodes` (array of `id`, `name`, `action` (`skip`, `build`, `rebuild`), `reasons`, and for grouped recipes `completed_units`, `total_units`) | Once, by `status`, after the text report |
| `build_report` | `report`: `distro_name`, `profile`, `target_arch`, `init_system`, `measured_sbu_seconds` (0 before the baseline is measured), `completed_count`, `total_count`, `total_elapsed_seconds`, `total_estimated_sbu`, `total_actual_sbu`, `total_estimated_disk_mb`, `total_actual_disk_mb`, `max_peak_rss_kb`, `max_peak_rss_node`, `nodes` and `slowest_nodes` (arrays of `id`, `name`, `status` (`completed`, `failed`, `building`, `pending`), `estimated_sbu`, `actual_sbu`, `elapsed_seconds`, `estimated_disk_mb`, `actual_disk_delta_mb`, `peak_rss_kb`); a measurement that is not available is `null` | Once, by `report`, after the text report |
| `finished` | `exit_code`, `status` (`ok` or `failed`) | Last, with the exit code the process returns |

`build` also writes:

| `event` | Fields | Written |
| --- | --- | --- |
| `build_started` | `rootfs`, `log_dir` (absolute), `resume`, `dry_run`, `estimated_disk_mb`, `nodes` (array of `id`, `name`, `estimated_sbu`, and `status` from the checkpoint: `completed`, `failed`, or empty) | Once, before the first package |
| `package_started` | `node_id`, `name`, `estimated_sbu`, `log` (package log path) | When a package starts |
| `package_finished` | `node_id`, `name`, `estimated_sbu`, `seconds`, `sbu` (measured), `log`, optional `peak_rss_kb`, `disk_delta_mb`, `rootfs_mb` | When a package is built and installed |
| `package_failed` | the fields of `package_finished`, `stopped` (true when a stop request interrupted it), and for a source failure `phase` (`sources`) and `error` (the reason) | When a package fails, also when its sources cannot be prepared |
| `package_skipped` | `node_id`, `name`, `estimated_sbu`, and from the earlier run that built it (`previous`: true) `seconds`, `sbu`, `log`, optional `peak_rss_kb`, `disk_delta_mb` | When `--resume` skips a completed package |
| `build_stopped` | `reason` (`break-at`, `stop-after-package`, or `interrupted`), `node_id` (the package that runs next on `--resume`), `log_dir` | When the build stops early |

Readers must ignore event types and fields they do not know. A command
killed by a signal writes no `finished` event; the reader takes the outcome
from the process status. Standard output and error are not repeated as
events.

```sh
./build/alfs-builder --events doctor-events.jsonl doctor --all
```

## Command summary

| Command | Purpose |
| --- | --- |
| `fetch` | Clone the configured book repositories; `--update` fast-forwards existing checkouts |
| `menu` | Interactively select packages, inspect SBU and disk-space estimates, save configuration, and run commands (`7:COMMANDS`) |
| `--events` | Global option, before the subcommand: write machine-readable JSON-lines events to a file or `fd:N` |
| `doctor` | Check the host programs, versions, and kernel features alfs-next itself needs (`--feature`, `--all`, `--live`, `--no-probe`), and report the processors, memory, and the storage of each `--path` directory (`--benchmark` also measures their write speed) |
| `check` | Run only the selected LFS or MLFS host requirements script (`--book`) |
| `plan` | Resolve selected packages and dependencies into a build plan and report total SBU and disk space |
| `build` | Execute a build plan in a staged target root filesystem |
| `installed` | List the target's installed-package database (`--rootfs`, `--json`, `--explicit-only`), or the packages the current books have newer versions of (`--upgradable`, `--config`, `--selected`, `--plan`) |
| `add` | Install add-on packages into an existing staged target or, with `--live` as root, the running system (`<node_id>...`, `--rootfs`, `--live`, `--logs`, `--reinstall`, `--reinstall-all`, `--dry-run`), or record packages a hand-built system already has (`--register`, `--base`, `--no-deps`, `--yes`) |
| `prefetch` | Download and checksum-verify every plan source artifact (`--plan`, `--sources`, `--cache-dir`, `-j`, `--verify-only`) |
| `status` | Inspect progress, preview `--resume` actions, and report total/remaining SBU and disk space (`--plan`, `--rootfs`, `--logs`, `--tests`, `--no-cascade`, `--verbose`) |
| `report` | Compare estimated and measured package time/SBU and rootfs disk deltas (`--plan`, `--rootfs`, `--logs`, `--all`) |
| `kernel-options` | List the kernel options the planned packages ask for, merged per symbol with the packages that ask (`--plan`, `--fragment`) |
| `files` | List installed files recorded for a package (`<node_id>`, `--rootfs`, `--logs`, `--json`) |
| `remove` | Uninstall packages using their manifests (`<node_id>...`, `--rootfs`, `--live`, `--logs`, `--recursive`, `--autoremove`, `--force`, `--dry-run`) |
| `owner` | Find which package manifest owns a rootfs path (`<path>`, `--rootfs`, `--logs`) |
| `pack` | Export binary packages (`tar.zst`, `deb`, `pacman`) from saved manifests (`--plan`, `--rootfs`, `--logs`, `--format`, `--out`) |
| `deploy` | Copy a staged rootfs onto its mounted target partition, writing only what changed (`--rootfs`, `--to`, `--delete`, `--dry-run`, `--logs`, `--force`, `--allow-unmounted`; root unless `--dry-run`) |
| `image` | Create a rootless bootable GPT disk image from a built rootfs (`--plan`, `--rootfs`, `--logs`, `--output`, `--format`, `--boot`, `--size`, `--esp-size`, `--cmdline`, `--no-initramfs`, `--dry-run`) |

## License

Copyright (C) 2026 Krizsán Péter

alfs-next is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. It is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
A PARTICULAR PURPOSE. See [LICENSE](LICENSE) for the full text.

The bundled libraries in `third_party/` keep their own licenses, found in
their directories: FTXUI, nlohmann/json, pugixml, toml++, zlib, bzip2, and xz
(liblzma) under permissive licenses (MIT, zlib, BSD-style, 0BSD), CLI11,
libarchive, and zstd under BSD licenses, and Bubblewrap under the LGPL-2.0 or
later; Bubblewrap is built as the separate program `libexec/alfs-next/bwrap`,
not linked into `alfs-builder`, and `cmake --install` puts its license in
`share/doc/alfs-next/bubblewrap/COPYING`.
