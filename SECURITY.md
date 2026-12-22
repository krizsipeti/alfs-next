# Security policy

alfs-next downloads source code from the Internet and runs the build commands
of the LFS family of books. This page describes what its sandbox protects
against, what it trusts, and how to report a vulnerability.

## Supported versions

Only the newest commit of the `main` branch is supported. Fixes are not
backported; `alfs-builder --version` names the commit a binary was built from.

## Reporting a vulnerability

Please report vulnerabilities privately through GitHub's
[private vulnerability reporting](https://github.com/krizsipeti/alfs-next/security/advisories/new)
("Report a vulnerability" on the repository's Security tab). If that is not
possible, open an issue that asks for a private contact without describing
the problem. Include the `alfs-builder --version` output, the command line,
the target mode (staged or live), the output of `alfs-builder doctor`, and the
smallest plan or `distro.toml` that shows the problem. You will get an answer
as soon as the maintainer can look at it; please allow time for a fix before
publishing details.

## Threat model

### Trusted input

These are trusted as much as a shell script you run yourself:

- **The books** (the LFS, MLFS, BLFS, GLFS, and SLFS checkouts, `[books]`
  repositories and revision pins, `[books].custom_file`, and
  `[books].blfs_overlay` pages). Their commands become the build plan. A
  malicious book can make every package build do anything the sandbox allows.
- **The build plan** (`build-plan/`). It holds the exact commands that run.
  In particular, the plan embeds the book's `version-check.sh`, which `build`
  runs against the host's own tools (`check` runs the one in the book
  checkout the same way): it runs in a Bubblewrap sandbox that sees the host
  read-only and has no network, as the user who started alfs-next, in a
  temporary directory; there is no way to run it outside that sandbox. It can
  still read whatever that user can read. Never build a plan you did not
  create yourself or review.
- **`distro.toml`, `rules/*.toml`, and `alfs-versions.lock`.** They choose
  packages, sources, mirrors, configure flags, kernel versions, and the
  account settings written to the target. `distro.toml` may hold password
  hashes; keep it private (`.gitignore` excludes it).
- **The host**: its kernel, its Bubblewrap if `-DALFS_BUNDLED_BWRAP=OFF` or
  `ALFS_BWRAP` is used, and the programs `doctor` checks.

### Downloaded sources

Every source archive and patch is downloaded with libcurl over `http://`,
`https://`, or `ftp://` (a redirect cannot lead to any other scheme, and
`file://` is refused) immediately before its package needs it, and checked
against the checksum the book records. A cached or prefetched copy is checked
the same way before reuse. Some sources have no checksum in the books (most
BLFS patches, the Python modules, `certdata.txt` of make-ca): they are only
checked for being non-empty and for not being an HTML page, and each one
prints `[WARN] No checksum is recorded for ...` (and a `warning` event) when
it is downloaded, naming a plain `http://` or `ftp://` URL that served it.
Such a file is only as trustworthy as the server and the connection it came
from; stage it yourself in `[build].source_cache_dir` if that matters.

Source archives are unpacked in-process by the linked libarchive with only the
tar and zip formats and the built-in gzip, bzip2, xz, lzma, lzip, zstd, and
compress filters enabled, so no other archive format parser and no external
decompressor program is reachable from a downloaded file. A system libarchive
(`-DALFS_BUNDLED_ARCHIVE=OFF`) built without zlib, libbz2, liblzma, or libzstd
would decode that compression by running an external program instead; such a
filter is never enabled, and an archive that needs it fails with an error that
names the missing built-in support.

### What the sandbox protects

Every build step runs in Bubblewrap (`bwrap`) namespaces. alfs-next bundles
its own `bwrap`, which is never installed set-user-ID; a set-user-ID copy is
ignored.

- **Staged mode** (the default: `build`, and `add`/`remove` with `--rootfs`).
  Everything runs rootless, in a new user namespace mapped to the user who
  started alfs-next, with `--unshare-all` (no network: neither the host's
  network services nor its abstract UNIX sockets), `--disable-userns`
  (no nested user namespaces), and only the target root filesystem writable:
  - host-cross-toolchain steps see the host's `/` read-only, writable `/tmp`
    and `/dev/shm` tmpfs mounts, an empty `/run` (which hides the sockets kept
    there: the session bus and through it the systemd user manager, the gpg
    and ssh agents, container engines), and the target; they start from an
    empty environment and never source the host's `/etc/profile.d`;
  - chroot steps see only the target as `/`, with their own `/proc`, `/dev`,
    `/tmp`, `/run`, and a read-only `/sys`; "root" there is the unprivileged
    user outside. `chown` calls that cannot take effect are recorded by the
    `LD_PRELOAD` ownership recorder and applied only when the archive or disk
    image is written.

  A package build therefore cannot write to the host's files, reach the
  network, or gain privileges it did not have, short of a kernel or Bubblewrap
  vulnerability. Using the host's `/` as a staged target is refused.
  Host-side writes alfs-next itself makes into the target (configuration
  files, manifests, the installed-package database) resolve every path inside
  the target, so a link planted by a build command cannot redirect them onto
  the host.
- **Live mode** (`add --live` and `remove --live`, as real root).
  The target is the running system. The sandbox keeps the real root user
  (there is no user namespace) and only unshares the network, PID, IPC, UTS,
  and cgroup namespaces, hides the live `/tmp` and `/run`, and builds in
  `/var/tmp/alfs-sources`. Package commands **can change anything on the
  system**, exactly as if you ran the book's commands as root yourself; the
  sandbox only keeps them off the network and away from other processes.
  Host-cross-toolchain steps are refused in live mode.

### What the sandbox does not protect

- **Kernel and Bubblewrap vulnerabilities.** The sandbox is stronger
  containment than `chroot`, but it is not a virtual machine.
- **Packages that need the network.** Book pages that say an Internet
  connection is needed for building (BLFS `&build-use-internet;`: rust, cargo,
  librsvg, and others; the plan marks them `needs_network` and the build
  prints `[NET]`) run with the host's network (`--share-net`). Whatever their
  build scripts download (Rust crates, bootstrap compilers) is not verified by
  alfs-next, and they can reach every service on the host's network
  interfaces, the loopback interface included. The host's network namespace
  also holds its abstract UNIX sockets: sockets without a file, such as an X
  server's `@/tmp/.X11-unix/X0`, which accepts the user's own processes, so
  the empty `/tmp` and `/run` do not hide them. On Linux 6.12 and newer
  (Landlock ABI 6) alfs-next confines these steps with Landlock before
  Bubblewrap starts: they can connect, or send a datagram, only to abstract
  sockets created inside their own sandbox. On an older kernel, or with
  Landlock turned off, they can connect to every abstract socket of the host,
  and the build prints a warning when the first such package starts;
  `alfs-builder doctor` shows which of the two applies ("Landlock ABI").
  Pages that need the network only for their tests stay offline.
  Pass `build --offline` (or `add --offline`) to refuse any plan containing
  such a package instead: the run stops before anything executes and names
  the affected nodes, so the no-network sandbox guarantee is enforceable.
  The flag also stops the executor's own downloads: a source or firmware
  blob that is missing locally fails the build instead of being fetched.
- **The built system.** alfs-next builds what the books describe; it does not
  audit the resulting system's configuration. Review the generated accounts,
  `sudo` rules, network settings, and services before booting it.
- **Live installs.** In live mode the package's commands run as real root
  on the running system (see above).
- **The host requirements check.** `version-check.sh` sees the host's files
  read-only (see "Trusted input"); it cannot change them or reach the
  network, but it can read what the user who runs alfs-next can read.
- **Sockets outside `/run` and `/tmp`.** Host-cross-toolchain steps and
  `version-check.sh` get an empty `/run` and `/tmp`, but a socket elsewhere
  on the host that the user can reach, such as one in a home directory
  (Docker Desktop's, or an agent configured there), still accepts their
  connections: a read-only mount does not stop a connection. Abstract
  sockets, which have no file, are out of reach of every step without the
  network (see "Packages that need the network" for the steps with it).

### File tracking and removal

Per-package file manifests decide what `remove` deletes and what a rebuild
cleans up.

- **Overlay tracking** (`--track-method overlay`, the default when the probe
  succeeds) runs a package's chroot steps on an overlay, so exactly the
  package's own writes are recorded, and a failed package leaves the target
  untouched.
- **Snapshot tracking** (the fallback) compares the target before and after
  the package. Anything else that writes to the target meanwhile (on a live
  system: logs, caches, other programs) can be attributed to the package, so
  a later `remove` could delete it. In live mode the walk skips `/home`,
  `/root`, `/media`, `/mnt`, and `/var/tmp`, and records only directories in
  `/var/log`, `/var/cache`, `/var/spool`, and `/var/mail`; the rest of `/var`
  is walked, so a file a running service creates in `/var/lib` during the
  build is attributed to the package. Use `remove --dry-run` first.

### Other notes

- `deploy` runs as root and writes onto a mounted target; it refuses an
  unmounted target and mounted file systems below it unless told otherwise.
- The menu runs every subcommand as a child process with the same rights as
  the menu itself. Passwords typed in the menu are hashed with libxcrypt
  before they are written; plain text is never stored.
