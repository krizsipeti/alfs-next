# Custom Packages

Packages that no book has can be added as recipes in a TOML file named by
`[books].custom_file` in `distro.toml`. Each `[[package]]` entry becomes the
plan node `custom:<id>`, which can be selected in the menu's `5:CUSTOM` tab,
required by other custom packages, and built like a book package.

A recipe can also follow an upstream project: with a `[package.source]` table,
`alfs-builder custom-update` looks up the project's newest release, downloads
it, and records it with its SHA-256 in a lock file beside the recipes. `plan`
reads the release from that lock and never contacts the upstream itself, so a
plan always builds what was checked when the lock was written.

`alfs-builder custom-add <URL>` writes such a recipe from a project's address:
it finds the newest release, downloads it, tells its build system from the
files in the archive, and appends a recipe whose commands come from that
build system's template.

## Recipes

```toml
[[package]]
id = "pkcs11-helper"                 # node custom:pkcs11-helper; required
name = "pkcs11-helper"               # default: the id
version = ""                         # pins a release when [package.source] is set
context = "chroot_root"              # chroot_root, chroot_unprivileged, host_cross_user
menu_path = ["Custom", "Security"]   # default: ["Custom"]
required = ["blfs:openssl"]          # book-prefixed or custom: node IDs
recommended = []
optional = []
runtime = []
estimated_sbu = 0.2
estimated_disk_mb = 12
commands = [                         # run in the extracted source tree
  "./configure --prefix=/usr --disable-static",
  "make",
  "make install",
]

[package.source]                     # optional: follow upstream releases
type = "github"
repo = "OpenSC/pkcs11-helper"

[[package.artifacts]]                # optional: further files, such as patches
url = "https://example.org/pkcs11-helper-fix.patch"
filename = "pkcs11-helper-fix.patch"
hash_algo = "sha256"
checksum = "..."
```

A recipe without `[package.source]` works as before: its archive and patches
are the `[[package.artifacts]]` entries, and `version` is shown as written.
Those entries are checked when the file is read: the `filename` must be a
single file name for the sources directory, the `url` (which may be left out
for a file placed there by hand) must be an `http://`, `https://`, or `ftp://`
address naming a host (the scheme may be written in any case, as the downloader
accepts it), and a `checksum` needs `hash_algo = "sha256"` or `"md5"` with a
checksum of the matching length and hexadecimal characters. Two entries may
name the same file as mirrors of it; they belong to that one file in the
sources directory.

A recipe has either `commands` or `build` (below). The `id` is made of
letters, digits, `.`, `_`, `+`, and `-`, starting with a letter or digit, and
a key the format does not know is an error, so a typing mistake never goes
unnoticed; an `id` may also appear only once in the file.

## Build templates

Instead of `commands`, a recipe can name its build system and let alfs-next
write the commands, following the BLFS conventions:

```toml
[[package]]
id = "qbittorrent"
build = "cmake"                              # the template
configure_args = ["-D GUI=OFF"]              # added to the configure command
pre_commands = ["sed -i 's/-Werror//' CMakeLists.txt"]   # before configuring
post_commands = ["install -vm644 dist/unix/qbittorrent-nox.service /usr/lib/systemd/system"]
required = ["cmake", "blfs:qt6", "custom:libtorrent"]
source = { type = "github", repo = "qbittorrent/qBittorrent" }
```

| `build` | Configure | Build | Test | Install |
| --- | --- | --- | --- | --- |
| `meson` | `meson setup build --prefix=/usr --buildtype=release` | `ninja -C build` | `ninja -C build test` | `ninja -C build install` |
| `cmake` | `cmake -S . -B build -G Ninja -D CMAKE_INSTALL_PREFIX=/usr -D CMAKE_BUILD_TYPE=Release -W no-dev` | `ninja -C build` | `ninja -C build test` | `ninja -C build install` |
| `autotools` | `./configure --prefix=/usr --sysconfdir=/etc --localstatedir=/var --disable-static` | `make` | `make check` | `make install` |
| `autoreconf` | `autoreconf -fiv`, then as `autotools` | `make` | `make check` | `make install` |
| `make` | none (`configure_args` go to both `make` calls, such as `PREFIX=/usr`) | `make` | none | `make install` |
| `python` | none (`configure_args` go to `pip3 wheel`) | `pip3 wheel -w dist --no-build-isolation --no-deps --no-cache-dir "$PWD"` | none | `pip3 install --no-index --find-links=dist --no-user dist/*.whl` |
| `perl` | `perl Makefile.PL` | `make` | `make test` | `make install` |
| `cargo` | the locked crates unpacked into `vendor` (see "Rust crates") | `cargo build --release --locked --offline` | `cargo test --release --locked --offline` | `cargo install --path . --root /usr --locked --offline --no-track --target-dir target` |

- `configure_args`, `pre_commands`, and `post_commands` are shell text,
  inserted as written; they need `build`.
- The steps keep their roles: the test step runs only when tests are enabled
  (`[build].test_level`) and a failing test does not stop the build, as with
  the books' test commands. With tests off, the build's usual rewrite adds the
  Meson test switches and `-DBUILD_TESTING=OFF` to the configure command, and
  `meson setup` never downloads subprojects. `test_level = "critical"` runs
  only the base system's core packages' tests, so a custom package's test step
  runs with the default `all` (or `--tests`), never with `critical`.
- A template needs a chroot context (`chroot_root`, the default, or
  `chroot_unprivileged`): it installs into the target's `/usr`.
- Meson, Ninja, Autotools, pip, and Perl come with the base system; a `cmake`
  recipe needs the `cmake` package and a `cargo` recipe the `rust` package
  (`custom-add` adds them to `required`). For `cargo`, `configure_args` go to
  all three `cargo` commands (such as `--features x`).

### Rust crates

A Cargo build downloads its crates from crates.io, which the offline build
sandbox refuses. A `cargo` recipe therefore needs a release with a
`Cargo.lock`: `custom-add` and `custom-update` read it from the archive (never
extracting or running anything) and record every crates.io crate with its
SHA-256 in the lock (`crates = ["serde@1.0.219:<sha256>", ...]`). `plan` makes
each crate an artifact of the package
(`https://static.crates.io/crates/<name>/<name>-<version>.crate`), so
`prefetch` and `build` download and verify the crates like any source, before
the package enters the sandbox. The package's first step unpacks them into
`vendor/<name>-<version>` with the `.cargo-checksum.json` Cargo checks, and
appends to `.cargo/config.toml` the source replacement of crates.io by that
directory; `--locked --offline` then builds without the network. That
checksum file lists no per-file digests (`"files":{}`), which Cargo accepts
(rust-lang/cargo#11063): the crate archive itself was verified by its
SHA-256, and Cargo checks the same digest against the file's `package` field
before building the unpacked files.

A release without `Cargo.lock` (a library crate usually has none), or with a
crate from a Git repository or another registry, is refused: its crates cannot
be pinned by a checksum. Such a package needs its own commands.

## Upstream sources

`type` selects where releases come from; every other key is optional unless
the table says so. A key that the type does not use is an error, so a typing
mistake never goes unnoticed.

| `type` | Keys | Releases |
| --- | --- | --- |
| `github` | `repo` (`owner/name`, required), `tag_pattern`, `file_pattern` | The published releases of GitHub's REST API (drafts skipped). The release file is an asset named after the version (`.tar.xz` preferred to `.tar.bz2`, `.tar.gz`, `.zip`), else the tag's source archive. GitHub's SHA-256 of an asset is checked after the download. |
| `git` | `url` (`https://`, `http://`, `git://`, or the absolute path of a local repository; required), `tag_pattern`, `branch`, `archive` | The tags of the repository (`git ls-remote`). The file is the tag's source archive: GitHub, GitLab (`gitlab.com` and other `gitlab.*` hosts), and Codeberg archives are known; other hosts need `archive`. With `branch`, the newest commit of that branch is the release (version `git.<12 digits of the commit>`). |
| `html` | `url` (`https://` or `http://`, required), `file_pattern` | The links of a download page, such as a directory listing: every link to `<name>-<version>.<archive suffix>`. |
| `sourceforge` | `project` (required), `path`, `file_pattern` | The files of a project folder, read from SourceForge's feed (`/projects/<project>/rss?path=/<path>`), downloaded through `downloads.sourceforge.net`. The feed's MD5 is checked after the download. |

Further keys of every type:

- `series = "2"`: only versions starting with these numbers (SDL2's
  `release-2.x` tags in a repository that also has SDL3).
- `prerelease = true`: also accept pre-releases (`rc`, `alpha`, `beta`,
  `pre`, `dev`, `a1`, `b2`, and GitHub's pre-release mark).
- `version` of the recipe pins that release exactly.

Versions are read from tags such as `v1.2.3`, `release-5.0.3`,
`<name>-1_2_19` (underscores become dots when there is no dot), and from file
names such as `<name>-1.2.3.tar.xz`, where `<name>` is the package ID, its
name, the repository name, or the SourceForge project, in any case. When an
upstream names its releases differently, `tag_pattern` or `file_pattern` is a
regular expression (ECMAScript) that must match the whole tag or file name,
with the version in its first group: `tag_pattern = "v(2\\..+)"` follows the
2.x tags only, `file_pattern = "qmplay2-src-(.+)\\.tar\\.xz"` picks a release
asset. Versions compare number by number (`1.10` is newer than `1.9`), and a
pre-release is older than its release (`2.0rc1` < `2.0` < `2.0.1`).

Examples from the packages this was designed for:

```toml
source = { type = "github", repo = "qbittorrent/qBittorrent" }          # tags release-X.Y.Z
source = { type = "github", repo = "libsdl-org/SDL_image", series = "2" }
source = { type = "git", url = "https://github.com/arvidn/libtorrent.git", tag_pattern = "v(2\\..+)" }
source = { type = "git", url = "https://gitlab.com/libosinfo/osinfo-db-tools.git" }
source = { type = "git", url = "https://codeberg.org/mbunkus/mkvtoolnix.git" }
source = { type = "html", url = "https://thekelleys.org.uk/dnsmasq/" }
source = { type = "html", url = "https://download.savannah.gnu.org/releases/dmidecode/" }
source = { type = "sourceforge", project = "minidlna", path = "minidlna" }
```

## Adding a package from its address: `custom-add`

```sh
./build/alfs-builder custom-add https://github.com/qbittorrent/qBittorrent
./build/alfs-builder custom-add https://github.com/libsdl-org/SDL_image --series 2
./build/alfs-builder custom-add https://thekelleys.org.uk/dnsmasq/ --dry-run
./build/alfs-builder custom-add https://example.org/tool.git --branch main --build make
```

The address can be a GitHub, GitLab (also other `gitlab.*` hosts), or
Codeberg repository (any page of it, `git@github.com:owner/name.git` too), a
SourceForge project or one of its file folders or downloads, the address of a
release archive (its directory becomes a download page source), a download
page, or another Git repository (which needs an `archive` template, so add it
by hand). The package ID is the repository or project name in lower case
(`--id` sets another, `--name` the shown name); `--series`, `--prerelease`,
`--tag-pattern`, and `--branch` (a Git repository's newest commit; a GitHub
repository is then followed as a Git source) go into the source table.

`custom-add` then works like `custom-update` for the new package (the same
download checks, the lock entry, the copy in the source cache) and reads the
top of the downloaded archive, without extracting or running anything in it,
to tell its build system. The first match wins:

1. `pyproject.toml` with a `[build-system]` or `[project]` table: `python`;
2. `meson.build`: `meson`;
3. `configure`: `autotools` (a release tarball, even beside a `CMakeLists.txt`);
4. `CMakeLists.txt`: `cmake`;
5. `configure.ac` or `configure.in`: `autoreconf` (a Git tag archive);
6. `setup.py`: `python`;
7. `Cargo.toml`: `cargo` (with its `Cargo.lock`, see "Rust crates");
8. `Makefile.PL`: `perl`;
9. `GNUmakefile`, `makefile`, or `Makefile`: `make`, with `PREFIX=/usr` or
   `prefix=/usr` as the Makefile spells its prefix variable.

`--build` overrides the guess (with a note when the release looks different).
When nothing fits, `custom-add` names the files it found and asks for
`--build`. Notes name other build systems the archive has files of, and
`go.mod` or `package.json` (and `Cargo.toml` beside another build system),
whose dependencies would be downloaded while building, which the offline
sandbox refuses.

The recipe is appended to the custom packages file (created when missing; a
link is followed, so its target gets the recipe), with a comment saying where
and when it came from, and the file is checked to read back before anything
is written. The recipe's `required` and `optional` lists come from the
dependencies the release declares (next section). `--dry-run` prints the recipe and
writes nothing (no lock, no source cache). With `--events`, the package is a
`step` event (`custom/<id>`) and a `summary` event (`Custom package added`, or
`Custom package preview` for a dry run) ends the run.

## In the menu

The menu's Commands tab has forms for `custom-add` and `custom-update`; after
a successful run it reloads the package tabs. The `5:CUSTOM` tab's inspector
shows each package's upstream, its locked release (or that `custom-update`
must lock one first), its build template, and its declared dependencies
([menu](menu.md)).

## Dependencies

`custom-add` reads the build files of the release from the archive (never
extracting or running them): `meson.build`, `CMakeLists.txt`, `configure.ac`
or `configure.in`, and `pyproject.toml`, at the top of the tree and one
directory below it, but not in directories of bundled code (`subprojects`,
`third_party`, `vendor`, `external`, `deps`, ...), at most 64 files of up to
1 MiB each. It collects:

| File | Declarations |
|---|---|
| `meson.build` | `dependency()` (pkg-config names), `find_library()`, `find_program()` |
| `CMakeLists.txt` | `find_package()`, `pkg_check_modules()`, `pkg_search_module()`, `find_library()`, `find_program()` |
| `configure.ac` | `PKG_CHECK_MODULES`, `PKG_CHECK_EXISTS`, `AC_CHECK_LIB`, `AC_PATH_PROG(S)`, `AC_CHECK_PROG(S)` |
| `pyproject.toml` | `[build-system].requires`, `[project].dependencies` |

The scanners understand each language's quoting and comments but evaluate
nothing: a name from a variable is left out, and a declaration inside a
condition counts as written. A declaration is optional when the build goes on
without it: Meson's `required: false` or a feature option, CMake without
`REQUIRED`, an Autoconf not-found action that is no `AC_MSG_ERROR`, a Python
environment marker, or a file in a test, example, or documentation directory.

Each name is then looked up among the packages that the configuration loads
(the base book, the other books, and the custom packages):

1. `rules/dependency_names.toml` decides first: per kind (`[pkg-config]`,
   `[cmake]`, `[library]`, `[program]`, `[python]`) it maps a name to a page
   ID (`"gio-2.0" = "glib2"`), or to `""` for what the base system or the C
   library provides (`Threads`, `m`, `pkg-config`).
2. Otherwise the name is compared with the page IDs, then the package names,
   then the source archive and group member names of the loaded packages; each
   as written, without its version suffix (`glib-2.0` → `glib2`, `glib`),
   without `+` (`gtk+-3.0` → `gtk3`), and with or without `lib` (`libcurl` →
   `curl`, `x11` → the `libX11` member of the Xorg Libraries).
3. When several books have the name, LFS/MLFS wins (the base system: no
   dependency needed), then BLFS, GLFS, SLFS, and the custom packages.

A required declaration of a found package goes to `required` (as its node ID,
such as `blfs:freetype2`), an optional one to `optional`. The recipe's
comment lists every declaration with what it was matched to (`base system`,
a node ID, or `not found`), and a note names the required ones no package
provides: write a recipe for them, or a rule in `rules/dependency_names.toml`
(a copy in the working directory is read first). Check the lists before
building: a dependency a build file declares only under a condition may not
be needed, and one it finds without declaring (a header probe) is missing.
When the books cannot be loaded, only the custom packages are matched, with a
note.

The lock entry records the declarations as `dependencies =
["pkg-config:freetype2", ...]`; `custom-update` reads every new release's build
files the same way and warns about the dependencies it declares that the
locked release did not, so the recipe can be updated before it is built.

## The lock file and `custom-update`

The lock is the recipes file with the suffix `.lock` (`custom.toml` →
`custom.lock`). `custom-update` writes it; commit it next to the recipes to
build the same releases elsewhere.

```toml
schema = 1

[release."hello"]
version = "2.4.1"
tag = "v2.4.1"
url = "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1.tar.xz"
filename = "hello-2.4.1.tar.xz"
sha256 = "<SHA-256 of the downloaded file>"
size = 1234
upstream_checksum = "sha256:<the digest GitHub lists>"
source = "{\"repo\":\"example/hello\",\"type\":\"github\"}"
resolved_at = "2026-12-23T10:00:00Z"
dependencies = ["cmake:zlib", "pkg-config:libpng"]
```

`plan` gives a tracked package the locked version and puts the locked file
first among its artifacts, with its SHA-256, so `prefetch` and `build` verify
it like any book source. The plan's `config_hash` includes the lock, so the
menu reports a plan as out of date after `custom-update` locked a new release.
`plan` and `add` refuse a tracked package that has no locked release, or whose
`[package.source]` (or pinned `version`) changed since the lock was written
(the `source` key records the settings); the menu and `installed` list such a
package without its upstream release and print the same hint.

```sh
./build/alfs-builder custom-update                   # every tracked package
./build/alfs-builder custom-update qbittorrent       # only these IDs
./build/alfs-builder custom-update --check           # report newer releases; change nothing
./build/alfs-builder custom-update --refresh         # download the locked releases again
```

- The custom packages file comes from `-c/--config` (`[books].custom_file`),
  or from `--file`.
- A package whose lock entry already records the newest fitting release is not
  downloaded again (`--refresh` does, and warns when the file changed
  upstream).
- Each download goes through the same code as book sources (`[mirrors]`,
  `[build].download_retries` and `download_timeout`, the archive signature
  check, http/https/ftp only) into a private temporary directory; the upstream
  checksum is verified, the SHA-256 is computed, and the file is also copied
  into `[build].source_cache_dir` (or `--source-cache-dir`) when one is set,
  where `prefetch` and `build` find it.
- The lock is written atomically after every package, so a failure or Ctrl+C
  keeps what was done. A failing package does not stop the others; the exit
  code is 1 when any failed. A full update without IDs drops the entries of
  packages that are no longer tracked.
- For a recipe with `build`, the new release is checked for the files of its
  build system (the files `custom-add` looks for): a release without
  them is locked with a warning naming the build system it looks like, so the
  recipe can be fixed before `build` runs it.
- The build files of every new release archive are read for its dependencies
  (see "Dependencies"); the lock records them, and the ones the locked release
  did not declare are a warning. An archive that cannot be read is locked
  with a warning.
- With `--events`, each package is a `step` event (`custom/<id>`) and a
  `summary` event ends the run.

`git ls-remote` runs with the URL after `--`, without prompts
(`GIT_TERMINAL_PROMPT=0`), only over Git's file, git, http, and https
transports, and is stopped after a minute. GitHub answers 60 API requests an
hour without a token; with `GITHUB_TOKEN` (or `GH_TOKEN`, as GitHub Actions
names it) in the environment, alfs-next sends that token as a bearer token
with its API requests only — never with a download — which raises the limit.
Without a token, a long list of `github` sources may need a second run an
hour later (`git` sources do not use the API).

The token is built only for the API base the release list is read from
(`https://api.github.com`). libcurl drops an `Authorization` header when a
redirect leads to another host (since 7.58.0), so following a release asset
to a CDN or another host never carries the token. A run that points the API
at a mirror sends the token to that mirror and to no other host. Over plain
`http://` the token goes only to a loopback mirror, never in cleartext to a
remote host.

## Not yet supported

Go modules and npm packages are not downloaded ahead of the build: `go.sum`
pins modules by a hash of their file tree rather than of a downloadable file,
and `package-lock.json` by SHA-512 integrity values, so both need their own
verification first. A Go or npm project needs its own commands, with its
dependencies vendored into the release.
