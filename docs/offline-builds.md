# Offline optional dependency handling

[Back to the README](../README.md)

Chroot package build commands automatically use Meson's `--wrap-mode=nodownload` for `meson setup` and CMake's `-DFETCHCONTENT_FULLY_DISCONNECTED=ON` for configure invocations (every `cmake` call, `cmake --preset` included, except the `--build`, `--install`, `--open`, `--workflow`, `--find-package`, `--list-presets`, `--version`, `--help`, `-E`, and `-P` modes) unless the command already supplies the setting. Only commands the shell runs get the flags: text in comments, quotes, and here-document bodies, words that are not in command position (`which cmake`, `command -v cmake`), and a bare `cmake` without arguments stay as written. These defaults prevent configure steps from trying to fetch optional projects in the network-isolated build environment (the sandbox is network-isolated for every package except the `needs_network` ones described under [Enforcing an offline build](#enforcing-an-offline-build---offline) below).

The BLFS make-ca page runs `make-ca -g`, which downloads Mozilla's CA list
(`certdata.txt`) during the build. alfs-next makes that file a source of the
make-ca package instead: the executor and `prefetch` download it once into the
source cache like any tarball (it has no published checksum), and the command
becomes `make-ca -C /sources/certdata.txt`. The `update-pki` timer installed
on the target still runs `make-ca -g` later, with network.

Cycle-breaker TOML entries accept `configure_target = "primary"` (the default) to apply configure flags only to the first command block that contains a configure invocation in a pass-1 recipe, or `configure_target = "all"` to apply them to every matching invocation. A rule only fires when the cycle is really active for the configured dependency classes (`before` references `target` and `target` references `before`); whenever a pass-1 node is scheduled, the complete package is scheduled too and rebuilt after the cycle partner. `rules/optional_flags.toml` records conditional optional-dependency fallbacks for BLFS packages (`[[rule]]`) and corrections of book errors (`[[require]]`: `package`, `dependency` as the book references it, and `reason`), which make a dependency the book lists as recommended, optional, or run-time only a required one before resolution, so it is scheduled and built first; for example libass needs HarfBuzz although the book lists it as optional, and docbook-xsl registers its stylesheets with libxml2's `xmlcatalog` although the book lists libxml2 only at run time (without the catalog entries `xsltproc --nonet` cannot find the stylesheets, and polkit's man pages fail). CMake flags are only injected into configure invocations, never into `cmake --build`, `cmake --install`, `cmake -E`, or `cmake -P`. A rule handles `./configure`, `meson setup`, and `cmake` of one command block independently, and only a tool it has flags for makes a block the primary configure command.

## Enforcing an offline build (`--offline`)

Those defaults cover optional-dependency downloads inside the sandbox, but
they are not a complete offline guarantee on their own. Two things still
reach the network by default: `build` downloads any missing source just in
time (prefetching stages and checksum-verifies files; it does not stop a
later download of anything absent), and packages whose book page says an
Internet connection is needed for building (the plan marks them
`needs_network`: BLFS `&build-use-internet;`, rust, cargo, librsvg, ...)
run their build steps with the host's network, printing `[NET] <node-id>`.

`build --offline` (and `add --offline`) make the guarantee enforceable. The
build refuses a plan that contains a `needs_network` package before anything
runs, naming the affected nodes, instead of granting those steps the host
network, and it refuses its own downloads: sources already in the sources
directory, the prefetch cache, or the download cache are reused, but an
artifact none of them holds fails its package before a transfer is
attempted. Kernel firmware staging obeys the same rule — no release
discovery over the network, and no download of a blob that is not already
staged or cached. Combined with `prefetch` — or `prefetch --verify-only`,
which checks the staged sources without any network transfer — every
sandboxed package step then runs without network access and nothing else
reaches the network either:

```sh
./build/alfs-builder prefetch --plan build-plan --rootfs /mnt/lfs --verify-only
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs --offline
```

Without the flag, the offline wording elsewhere describes the default, not a
guarantee; see [Execute a plan](execution.md#strict-network-denial---offline)
and [Security](../SECURITY.md).


`alfs-next` is a C++20 command-line tool for selecting packages from the Linux
From Scratch (LFS), Multilib Linux From Scratch (MLFS), Beyond Linux From
Scratch (BLFS), Gaming Linux From Scratch (GLFS), and Supplemental Linux From
Scratch (SLFS) books, resolving their
dependencies into a build plan, and executing that plan.
