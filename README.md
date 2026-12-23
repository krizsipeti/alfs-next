# alfs-next

[![CI](https://github.com/krizsipeti/alfs-next/actions/workflows/ci.yml/badge.svg)](https://github.com/krizsipeti/alfs-next/actions/workflows/ci.yml)

`alfs-next` is a C++20 command-line tool for selecting packages from the Linux
From Scratch (LFS), Multilib Linux From Scratch (MLFS), Beyond Linux From
Scratch (BLFS), Gaming Linux From Scratch (GLFS), and Supplemental Linux From
Scratch (SLFS) books, resolving their
dependencies into a build plan, and executing that plan.

## Features

- **One plan from five books.** Packages chosen from LFS, MLFS, BLFS, GLFS,
  and SLFS (and your own custom pages) are resolved, dependency cycles
  included, into a content-addressed `build-plan/` directory with SBU and
  disk-space estimates.
- **Rootless, offline builds.** Every package runs inside a Bubblewrap
  sandbox (a bundled `bwrap`) in a user namespace without network access;
  sources are downloaded and checksum-verified just before a package needs
  them, or ahead of time with `prefetch`. The one exception: a book page
  that says an Internet connection is needed for building (rust, librsvg,
  and others) runs its steps with the host's network and prints `[NET]`
  ([Security](SECURITY.md) documents it). `build --offline` (and
  `add --offline`) refuse a plan containing such a package before anything
  runs and refuse to fetch anything missing locally — a source or firmware
  blob the caches do not hold fails the build instead of being downloaded —
  so the offline guarantee is enforceable; `prefetch` only stages
  sources and does not by itself make a later build offline.
- **Safe resume.** `build --resume` skips what is unchanged and rebuilds what
  changed, plus everything that depends on it.
- **CPU presets.** `target_cpu` picks a processor (Intel's from the Pentium
  and AMD's from the K5 on, the x86-64 levels, generic 32-bit classes, or
  presets of your own): it limits the target architecture to what the CPU
  runs, adds its `-march` flags to the optimization presets, and makes the
  book's GCC default to it; an x86_64 host also builds `i686` and `i586`
  systems ([CPU presets](docs/cpu-presets.md)).
- **An interactive menu.** `alfs-builder menu` selects packages, edits
  `distro.toml`, and runs every subcommand from generated forms, with a live
  build dashboard and log viewer.
- **Package management for the result.** Per-package file manifests,
  `installed`/`files`/`owner`, `add` and `remove` on a staged target or the
  running system, binary packages (`tar.zst`, `deb`, `pacman`), `deploy` onto
  a mounted target, and bootable disk images (`image`).
- **Machine-readable events** (`--events`) for front ends and CI.

## Requirements

Building alfs-next needs Linux, a C17 and C++20 compiler with C++20
`std::format`: GCC 13 or newer, or Clang 17 or newer with libstdc++ 13 or
libc++ 17 (CMake stops early with an older one). CI tests GCC 15 and 16 and
Clang 21, and only those are kept free of warnings; older compilers within the
minimums may warn. It also needs CMake 3.20 or newer, and the OpenSSL (libcrypto), libcurl, and libxcrypt
(`crypt.h`, `libcrypt`) development files, and for building 32-bit x86
systems a C compiler that links 32-bit programs (`gcc-multilib`). Every other
library, and Bubblewrap, is bundled in `third_party/` as a Git submodule. At
run time the host needs unprivileged user namespaces, `bash`, and `git`
(and IA32 emulation for 32-bit systems); `alfs-builder doctor` checks
everything alfs-next needs, and `alfs-builder check --book lfs`
runs the book's own host requirements script. The full list, with the
optional image tools and the AppArmor note for Ubuntu 23.10 and newer, is in
[docs/installation.md](docs/installation.md#requirements).

## Build and install

```sh
git clone --recurse-submodules https://github.com/krizsipeti/alfs-next.git
cd alfs-next
cmake -S . -B build
cmake --build build --parallel "$(nproc)"
ctest --test-dir build --output-on-failure
```

The executable is `build/alfs-builder`; it can be run from the build tree.
`cmake --install build` (with `--prefix` or `CMAKE_INSTALL_PREFIX`) installs
`bin/alfs-builder`, its helpers under `libexec/alfs-next/`, the rule files
under `share/alfs-next/rules/`, and this documentation under
`share/doc/alfs-next/`. See [docs/installation.md](docs/installation.md) for
the build options and [CONTRIBUTING.md](CONTRIBUTING.md) for development.

## Quick start

```sh
cp distro.example.toml distro.toml           # choose profile, books, packages
./build/alfs-builder doctor                  # check the host
./build/alfs-builder fetch --config distro.toml
./build/alfs-builder check --book lfs --config distro.toml
./build/alfs-builder plan --config distro.toml
./build/alfs-builder prefetch --plan build-plan
./build/alfs-builder build --config distro.toml --plan build-plan --rootfs /mnt/lfs
```

`alfs-builder menu --config distro.toml` does the same interactively. The
build runs rootless in a staged target (`/mnt/lfs` must be writable by you)
and writes `alfs-rootfs.tar.zst`; `--resume` continues an interrupted build.
`prefetch` stages and checksum-verifies sources ahead of time, but does not
make the build offline by itself: packages whose book page needs the
Internet still get it (`[NET]`), and `build --offline` refuses such a plan
and any build that would fetch a source or firmware blob missing locally.
A base-system plan needs `[system].root_password_hash`, set under
Settings -> Users & Passwords in the menu. `./build/alfs-builder --help` and
`./build/alfs-builder <command> --help` list every option, and
`./build/alfs-builder --version` prints the version.

## Documentation

| Topic | Contents |
| --- | --- |
| [Installation](docs/installation.md) | Requirements, host programs and kernel features, the sandbox environment, submodules, build and test |
| [Configure and create a build plan](docs/configuration.md) | `distro.toml`, books and revision pins, menu settings, generating the plan, which book commands run, kernel version and options, users and passwords |
| [Run commands from the menu](docs/menu.md) | The Commands tab, workflow, status and report views, saved defaults, run history, building from the menu |
| [Execute a plan](docs/execution.md) | `build`, downloads and mirrors, jobs and memory, build trees in RAM, `prefetch`, output and file tracking, BLFS overlay pages, optimization, `--resume` |
| [Custom packages](docs/custom-packages.md) | `[books].custom_file` recipes, build templates, following GitHub, Git, download-page, and SourceForge releases, the lock file, `custom-add`, `custom-update`, dependency mapping (`rules/dependency_names.toml`) |
| [CPU presets](docs/cpu-presets.md) | `target_cpu`, the shipped presets, your own preset files, and how a target CPU changes the optimization flags |
| [Inspect, add, and remove installed packages](docs/packages.md) | `installed`, `files`, `owner`, `add`, `remove`, staged versus live targets, `deploy` |
| [Machine-readable events](docs/events.md) | The `--events` JSON-lines format |
| [Offline optional dependency handling](docs/offline-builds.md) | Meson/CMake offline flags, `build --offline` enforcement, make-ca, cycle-breaker and optional-flag rules |
| [Test catalog](docs/tests.md) | Which test file covers what |
| [Security](SECURITY.md) | Threat model and how to report a vulnerability |
| [Contributing](CONTRIBUTING.md) | Development workflow, coding standards, tests |

## Command summary

| Command | Purpose |
| --- | --- |
| `fetch` | Clone the configured book repositories; `--update` fast-forwards existing checkouts |
| `custom-add` | Add a package from a project's address: find its newest release, download it, tell its build system, map the dependencies its build files declare to book and custom packages, and append a recipe with the matching build template (`URL`, `--id`, `--build`, `--series`, `--branch`, `--dry-run`, `--file`) |
| `custom-update` | Look up the newest upstream releases of the tracked custom packages, download them, and lock them with their SHA-256 for `plan` (`[ID]...`, `--check`, `--refresh`, `--file`, `--source-cache-dir`) |
| `menu` | Interactively select packages, inspect SBU and disk-space estimates, save configuration, and run commands (`7:COMMANDS`) |
| `--events` | Global option, before the subcommand: write machine-readable JSON-lines events to a file or `fd:N` |
| `--version` | Global option: print the alfs-next version (project version and `git describe` of the checkout it was built from) |
| `doctor` | Check the host programs, versions, and kernel features alfs-next itself needs (`--feature`, `--all`, `--live`, `--no-probe`), and report the processors, memory, and the storage of each `--path` directory (`--benchmark` also measures their write speed) |
| `check` | Run only the selected LFS or MLFS host requirements script (`--book`) |
| `plan` | Resolve selected packages and dependencies into a build plan and report total SBU and disk space |
| `build` | Execute a build plan in a staged target root filesystem (`--offline` refuses a plan whose packages need the network while building and refuses to fetch a source or firmware blob that is missing locally) |
| `installed` | List the target's installed-package database (`--rootfs`, `--json`, `--explicit-only`), or the packages the current books have newer versions of (`--upgradable`, `--config`, `--selected`, `--plan`) |
| `add` | Install add-on packages into an existing staged target or, with `--live` as root, the running system (`<node_id>...`, `--rootfs`, `--live`, `--logs`, `--reinstall`, `--reinstall-all`, `--dry-run`, `--offline`), or record packages a hand-built system already has (`--register`, `--base`, `--no-deps`, `--yes`) |
| `prefetch` | Download and checksum-verify every plan source artifact (`--plan`, `--rootfs`, `--sources`, `--source-cache-dir`, `-j`, `--verify-only`) |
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
