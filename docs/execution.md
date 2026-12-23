# Execute a plan

[Back to the README](../README.md)

Execute the plan directory in the target root filesystem. The default root filesystem is
`/mnt/lfs`; after successful execution, the tool creates the single compressed
installable artifact `alfs-rootfs.tar.zst`:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs
```

A plan for a 32-bit x86 system (`target_arch` `i686` or `i586`) is built on an
x86_64 host: its chroot steps run as 32-bit programs, with the `PER_LINUX32`
personality and the 32-bit builds of the preload libraries, and its
cross-toolchain steps as x86_64 programs. Before anything changes, `build`
and `add` check that the kernel runs 32-bit programs and that this alfs-next
has its 32-bit libraries, and refuse a plan for any other architecture than
the host's ([32-bit systems](cpu-presets.md#32-bit-systems)).

The root filesystem may be reached through symbolic links (`/home -> var/home`
on Fedora Atomic, a `/mnt/lfs` that links to another disk): the links leading
to it, to the sources directory, and to the build tree directories are
resolved before the first step, so `LFS` and the logs show the resolved path,
and a checkpoint written through the link still resumes. A link inside the
root filesystem is never followed, since a build step could have planted it,
and libarchive refuses to extract through one: give a sources directory that
lives elsewhere with `--sources` instead of linking `<rootfs>/sources` to it.
A link found in place of `<rootfs>/sources` (or of a directory leading to a
sources directory inside the rootfs) before a package's sources are prepared,
or after its commands ran, fails that package instead of being followed.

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

## Parallel jobs and memory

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

## Build trees in RAM or on a fast disk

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

## Keep a build tree (for example the kernel)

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
./build/alfs-builder prefetch --plan build-plan --rootfs /mnt/lfs \
    --source-cache-dir /var/cache/alfs/prefetched -j 8
```

`-p,--plan` selects the build-plan directory, `--rootfs` the target root
filesystem whose `sources/` directory receives the artifacts, as in `build`
(default `/mnt/lfs`, so `/mnt/lfs/sources`), `-s,--sources` another directory
for them instead (it cannot be combined with `--rootfs`), and `-j,--jobs` the
worker count, which is clamped to `1`–`16`. `--source-cache-dir` names the
prefetched source cache (`[build].source_cache_dir`), as it does for `build`
and `add`; their `--cache-dir` is the separate download cache
`[build].cache_dir`. `prefetch --cache-dir` is the old name of
`--source-cache-dir`: it still works, with a warning, but is no longer listed
by `--help` or the menu. Pass `--verify-only` to check the sources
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
files, comparable to `jhalfs`' `SRC_ARCHIVE` (`--source-cache-dir` of
`prefetch`, `build`, and `add` overrides it; `build` also takes it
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
an archive (`.tar.xz`, `.txz`, `.tar.gz`, `.tgz`, `.tar.bz2`, `.tar.zst`,
`.tar.lz`, `.tar`, or `.zip`, in any case: the names the build extracts) must
start with an xz, gzip, bzip2, zstd, lzip, zip, or tar signature, and any
other file (a patch, for example) is refused when the server says it is
`text/html` or it starts like an HTML page (after a byte-order mark, an XML
declaration or other `<?...?>` processing instructions, or comments). Such a
body is a failed transfer like an empty one;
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
Staging sources, however, does not make that build offline: `build` still
downloads any missing artifact just in time, and a package whose book page
says an Internet connection is needed for building (`needs_network`) runs its
steps with the host's network. Use `--offline` (see
[Strict network denial](#strict-network-denial---offline)) to make the
offline guarantee enforceable.

## Strict network denial (`--offline`)

Sandboxed package steps run without network access by default. The exception
are packages whose book page says an Internet connection is needed for
building: the plan marks them `needs_network` (BLFS `&build-use-internet;`:
rust, cargo, librsvg, and others), their steps share the host's network, and
the build prints `[NET] <node-id>` when such a package starts (documented in
[Security](../SECURITY.md)).

`build --offline` (and `add --offline`) refuse such a plan before anything
runs, naming the packages that need the network, so an offline build can be
enforced instead of assumed:

```sh
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --offline
```

```text
Fatal error: --offline refuses this plan: package(s) that need network access while building: blfs:rust. Drop --offline to let them share the host network.
```

The check is plan-level: any `needs_network` package in the plan stops the
run, even one a `--resume` build would skip.

`--offline` also stops the executor's own downloads. Sources already in the
sources directory, the prefetch cache, or the download cache are reused as
usual, but an artifact none of them holds fails its package at the sources
phase before any transfer is attempted:

```text
--offline refuses this build: source file(s) are missing locally and fetching them needs the network: bash-5.3.tar.xz. Prefetch them into the sources or cache directory, or drop --offline.
```

Kernel firmware staging follows the same rule: release discovery (the
`git ls-remote` that finds the newest release tag) is skipped — the
configured revision, the newest verified release already in the cache, or
the built-in fallback is used instead — and a firmware blob that is neither
staged in the rootfs nor in the source cache fails the build rather than
being downloaded.

Together with `prefetch --verify-only` (which checks the staged sources
without a network transfer), `--offline` makes an offline build verifiable:
every sandboxed step keeps the sandbox's no-network default, sources come
from the staged directory or the local cache, and nothing else reaches the
network either. Without `--offline`, prefetching alone does not guarantee an
offline build, because `build` downloads missing artifacts just in time and
grants the host network to `needs_network` packages.

Use `--output` to choose another `.tar.zst` artifact path. The archive includes

## Output, logs, and file tracking

an `ALFS-BUILD.json` manifest with the profile, the source-book revisions, and
the alfs-next version that built it (`tool_version`, as `--version` prints it). To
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
package starts instead.

Rootless chroot ownership changes are recorded in the rootfs's own
`var/lib/alfs/ownership-map.tsv`, next to `installed.json`, so the owners
travel with the rootfs, and applied to the final tar headers, including
numeric UID/GID and account names from the target rootfs. Files without
recorded ownership changes are archived as `root:root`; `/sources` and `/tmp`
ownership entries are excluded. A rootfs built by an earlier release has the
map in `logs/ownership-map.tsv`: the next `build` or `add` of that rootfs moves
it into the rootfs when the logs' `build-state.json` names the rootfs, and
says so with an `[OWNERS]` line. A map that another build left in the logs
directory is not moved and not read.

`--dry-run` prints the commands each package would run without running them,
and changes neither the rootfs, the checkpoint, nor the output archive:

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
itself). A manifest records permissions, ownership (from the rootfs's
`var/lib/alfs/ownership-map.tsv` for a staged tree, the real owners on a live
system),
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
  is journaled, so an interrupted one is finished on the next run. The staging
  directory is reached without following symbolic links: a link that a build
  step put on the way to it (in place of `/var/lib/alfs`, for example), in
  place of one of its directories or files, or on the way to a separately
  mounted tree stops the build with an error naming it. This needs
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
system) works, and a failed rebuild leaves the old version installed. Its
commands get `CMAKE_INSTALL_ALWAYS=1`, `EU_INSTALL_ALWAYS_COPY=1`,
`PIP_FORCE_REINSTALL=1`, and `PIP_NO_DEPS=1` (unless the package sets them),
so CMake, Perl's ExtUtils::Install, and pip write every file again instead of
skipping the ones already in place. Once the new version is installed, files
the previous manifest lists but the new one does not are removed (preserving
paths still owned by other packages), except files the rebuild left alone:
with the same version all of them are kept, with a new one those below `/etc`
and `/var`, where packages install configuration only when it is missing
(OpenSSH's `sshd_config`, sudo's `sudoers`) or create state once (the D-Bus
machine ID). Kept files stay in the new manifest, and the package log lists
them (`[KEEP]`). With file tracking off, files of the previous install are
kept. `[WARN] File conflict` diagnostics are emitted to `stderr` if a package
overwrites a file tracked by another package:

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
`distro.toml` to a TOML file containing `[[package]]` entries (`id`, `commands`
or a `build` template such as `meson` or `cmake`, and optional `name`,
`version`, `context`, `menu_path`, `required`, `recommended`, `optional`, and
`[[package.artifacts]]`), which are loaded as `custom:<id>`. A recipe with a
`[package.source]` table follows the releases of a GitHub or Git repository, a
download page, or a SourceForge project: `custom-update` locks the newest one
with its SHA-256, and `plan` builds the locked release. `custom-add <URL>`
writes such a recipe from a project's address, with the build template of the
build system it finds in the release (see [Custom packages](custom-packages.md)).

## Extra BLFS pages (overlay)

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

## Optimization, chroot setup, and resume

The `[build]` optimization settings provide `optimize_preset = "none"`,
`"safe"`, `"aggressive"`, `"native"`, or `"custom"`. The safe preset uses
`-O2 -pipe`, aggressive `-O3 -pipe`; with a `[distro].target_cpu` both add the
CPU's `-march` flags and Rust's `-C target-cpu` ([CPU presets](cpu-presets.md)).
native uses `-O3 -pipe -march=native` (the build host's processor, so not with
a target CPU); custom reads `cflags`, `cxxflags`, `ldflags`,
and `rustflags`. Flags apply only to eligible chroot packages, never to
Chapter 5–6 host-cross toolchain nodes. Packages listed in
[`rules/opt_blacklist.toml`](../rules/opt_blacklist.toml)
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
just-in-time preparation happens before entering the sandbox (which is
network-isolated except for the `needs_network` packages described under
[Strict network denial](#strict-network-denial---offline); with `--offline`
a file that is missing locally is refused instead of fetched),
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
tree for inspection. Before a package is extracted, every directory in the
sources directory is removed: stale trees of failed packages, the members a
group recipe unpacked, and directories such as the `../build-tests` of the SDL
pages. So give `--sources` a directory that holds nothing but sources; a
download cache, source cache, logs, package, or build tree directory inside it
is refused when the build starts. When a package lists multiple source archives,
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

The book's two "Cleaning up" pages are base-system nodes of the plan,
although they have no package: `ch-tools-cleanup` (7.13) runs after the last
Chapter 7 package and removes the temporary system's documentation, its
libtool archives, and `/tools` (its backup and restore steps run outside the
chroot and stay out); `ch-system-cleanup` runs after the last Chapter 8
package, empties `/tmp`, and removes the libtool archives, the cross-toolchain
leftovers (`/usr/<triple>-lfs-linux-gnu` and `/usr/bin/<triple>-lfs-linux-gnu-*`),
and the `tester` account. The Stripping page is not a node: `--strip` does its
work. Like every base node, each cleanup page follows the node before it and
the next base node depends on it, so a rebuild of an earlier base package
runs the page again. Its `userdel -r tester` therefore runs only while the
account exists. After that, the test suites of rebuilt Chapter 8 packages
that switch to `tester` fail, which does not stop the build: test steps are
failure-tolerant.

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
`/etc/shells`, `/etc/inputrc`, `/etc/inittab` (SysV), `/etc/fstab`, and
`/etc/localtime` (when the configured zoneinfo file exists). The SysV files
follow the book: its init table, and the `/dev/shm` and `cgroup2` lines that
the bootscripts' `mountvirtfs` mounts from the fstab. After `make mrproper`, it copies a configured
`kernel_config` to the kernel tree's `.config` and runs `make olddefconfig`;
without a configured file, it runs `make defconfig`. With
`[system].kernel_package_options` it then applies the kernel options of the
planned packages (see [Kernel options the packages ask for](configuration.md#kernel-options-the-packages-ask-for)).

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
`[DRY-RUN FIRMWARE] Would ensure ...` without downloading or writing files.
linux-firmware keeps many names only as `Link:` lines of its `WHENCE` list
(for example `iwlwifi-cc-a0-77.ucode -> intel/iwlwifi/iwlwifi-cc-a0-77.ucode`),
which become symlinks only when the repository is installed, so no upstream
serves them by that name. When a name cannot be fetched, the build reads the
release's `WHENCE` (cached as `<tag or commit>/WHENCE`), follows the links
(chains, and links of a whole directory such as `nvidia/ad104 -> ad102`), prints
`[FIRMWARE] <name> is a link to <target> in release <tag>`, and fetches the
target, which is cached, checked, and staged under the name the kernel asks
for. If a blob cannot be fetched from any upstream, the build fails with each
attempted URL and why it failed (for example `HTTP 404`) and what `WHENCE`
said; pick a release that has the blob in `[firmware]`, or clear
`CONFIG_EXTRA_FIRMWARE` in the kernel `.config` when the blob is not
redistributable.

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

Plans made before the "Cleaning up" pages became nodes have neither of them.
A regenerated plan adds both, and `--resume` then rebuilds everything after
Chapter 7: the first Chapter 8 package and the first node after Chapter 8 now
follow a cleanup page, so their hashes change. `status` shows this before
anything runs. Do not pass `--no-cascade` for that run: the Chapter 7 cleanup
would remove the documentation of the finished packages, and nothing would
install it again.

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

### Resuming after system-configuration input changes

The Chapter 9–10 setup checkpoint records the system settings, distribution/init
identity, and SHA-256 content digest of an explicitly supplied `fstab_file`.
Kernel-only configuration is not part of this setup snapshot. Resume (including
its dry run) refuses changed inputs before running packages, rather than silently
retaining stale configuration or overwriting locally edited target files.
Completed legacy checkpoints without an input snapshot also require review.

When refused, manually reconcile the target `/etc` files with the regenerated
plan, preserving intentional local edits. The error prints the current input
snapshot. After reconciliation, acknowledge it by resuming with
`--accept-system-config` (`build --resume` or `add`), which stores the current
snapshot as `system_config_inputs` in the build's `logs/build-state.json` and
goes on; its dry run only says it would. Do not clear `system_config_completed`
instead: that would rerun setup, including the explicit fstab installation. This
acknowledgment does not write target files; it records that the operator has
reconciled them. Further input changes require another review. Missing or
unreadable external inputs are errors, not cache hits.

`status` uses the same input assessment as resume. Changed inputs and completed
legacy checkpoints are shown as **blocked: reconciliation required**, not as a
completed setup phase. Package predictions are unavailable while blocked (the
node list is empty); JSON status includes the reconciliation instructions in
`system_config_reconciliation`. Acknowledging the reconciled inputs restores the
normal status preview. Historical build reports remain readable.
