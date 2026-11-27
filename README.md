# alfs-next

`alfs-next` is a C++20 command-line tool for selecting packages from the Linux
From Scratch (LFS), Beyond Linux From Scratch (BLFS), Gaming Linux From
Scratch (GLFS), and Supplemental Linux From Scratch (SLFS) books, resolving their
dependencies into a build plan, and executing that plan.

## Requirements

- Linux, a C++20 compiler, and CMake 3.20 or newer
- Git
- OpenSSL and libcurl development files
- Threads support

Plan execution uses Linux namespaces and `chroot`. The required kernel
features, permissions, and target root filesystem must be available on the
machine running `build`.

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

## Build and test

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The CLI executable is `build/alfs-builder`. Display available commands and
options with:

```sh
./build/alfs-builder --help
```

## Configure and create a build plan

Create a local configuration from the example, then edit it to choose the
target architecture, init system, book repositories and branches, dependency
options, and selected packages:

```sh
cp distro.example.toml distro.toml
```

`distro.toml` is local configuration and is ignored by Git. The default book
directories are `books/lfs`, `books/blfs`, `books/glfs`, and `books/slfs`.

Fetch the configured book repositories:

```sh
./build/alfs-builder fetch --config distro.toml
```

Use `--update` to fast-forward repositories that have already been fetched.
Alternatively, `menu` opens the interactive package selector; `--fetch-books`
fetches missing books first:

```sh
./build/alfs-builder menu --config distro.toml --fetch-books
```

Generate a dependency-resolved plan (the default output is
`build-plan.json`):

```sh
./build/alfs-builder plan --config distro.toml
```

Use `--out` to choose another output file, `--rules` to select a different
cycle-breaker rules file, or `--fetch-books` to fetch missing book
repositories before planning.

## Execute a plan

Review the generated plan, then execute it in the target root filesystem. The
default root filesystem is `/mnt/lfs`:

```sh
./build/alfs-builder build --plan build-plan.json --rootfs /mnt/lfs --jobs 4
```

To print the package commands without executing them, use `--dry-run`. Package
test suites are skipped unless `--tests` is specified:

```sh
./build/alfs-builder build --plan build-plan.json --rootfs /mnt/lfs --dry-run
```

Build execution can make changes inside the target root filesystem and may
require elevated privileges. Review the plan and commands before running it.

## Command summary

| Command | Purpose |
| --- | --- |
| `fetch` | Clone the configured book repositories; `--update` fast-forwards existing checkouts |
| `menu` | Interactively select packages and save configuration |
| `plan` | Resolve selected packages and dependencies into a build plan |
| `build` | Execute a build plan in the target root filesystem |
