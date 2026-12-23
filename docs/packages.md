# Inspect, add, and remove installed packages

[Back to the README](../README.md)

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
rebuilt). The two flags exclude each other. Like `build`, `add --offline`
refuses to run when a selected package's book page says an Internet
connection is needed for building: the run stops before anything executes
and names the affected packages. It also refuses to fetch a source or
firmware blob that is missing locally, failing that package's build instead
(see
[Offline optional dependency handling](offline-builds.md#enforcing-an-offline-build---offline)).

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

## Staged target versus the running system

alfs-next works on two kinds of targets, and every command that changes one
says which it means:

- **Staged** (default, `--rootfs /mnt/lfs`): a target tree on the build host.
  `build` always creates one; `add` and `remove` can extend or shrink it later.
  Everything runs rootless in a user namespace, ownership is recorded in the
  rootfs's `var/lib/alfs/ownership-map.tsv` and applied when the archive,
  image, or deployment is made. Using the host's `/` as a staged target is
  refused.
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
(a `flock` on the rootfs directory itself), so two runs can never change the
same target at the same time.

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
`qcow2`), boot mode (`hybrid`, `uefi`, or `bios`), disk size (`auto`: the
rootfs without its sources plus a quarter and 512 MiB, at least 2 GiB, rounded
up to a whole MiB; or e.g. `4G` or `8192M`), ESP size in MiB, initramfs generation, and kernel command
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
file system its owner: the one recorded in the rootfs's
`var/lib/alfs/ownership-map.tsv`, or root (0:0) for everything else. A rootfs
built by an earlier release keeps that map in its build's logs directory
(`--logs`): when such a rootfs holds alfs-next's package database, a `--logs`
directory with neither the map nor the build's `build-state.json` (such as the
default `./logs` of another working directory) is refused, even by
`--dry-run`, because the recorded owners would be lost. The image is
written under a temporary name next to `--output` and renamed into place only
when it is complete, so a failed build leaves an existing image untouched.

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

## Deploy onto a slow target (USB stick, old disk)

Building directly on a USB stick or an old disk is slow, and every compile and
`make install` wears the device. Build the staged rootfs on fast local storage
instead (`--rootfs` on an SSD, with the build trees in RAM or on a fast disk,
see [Build trees in RAM or on a fast disk](execution.md#build-trees-in-ram-or-on-a-fast-disk)), then copy only the finished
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
temporary file renamed over the old one, hard links stay hard links, and every
file system the deployment wrote — the target's own and any mounted below it,
such as an ESP at `/boot/efi` — is flushed (`syncfs`) before `deploy` ends, so
the stick can be unmounted right away. The owners recorded while building
(the rootfs's `var/lib/alfs/ownership-map.tsv`, or `--logs` for a rootfs built
by an earlier release) are applied, everything else belongs to root, which is
why `deploy` needs root unless `--dry-run` is given. Like `image`, it refuses
a `--logs` directory with neither the map nor the build's `build-state.json`
when the rootfs has no map of its own but holds alfs-next's package database.
The mode is set again after every owner change, so set-user-ID programs
(`sudo`, `passwd`) keep their bits, and extended attributes such as the file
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
