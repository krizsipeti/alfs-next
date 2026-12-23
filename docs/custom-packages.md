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
commands = [                         # run in the extracted source tree; required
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

## Upstream sources

`type` selects where releases come from; every other key is optional unless
the table says so. A key that the type does not use is an error, so a typing
mistake never goes unnoticed.

| `type` | Keys | Releases |
| --- | --- | --- |
| `github` | `repo` (`owner/name`, required), `tag_pattern`, `file_pattern` | The published releases of GitHub's REST API (drafts skipped). The release file is an asset named after the version (`.tar.xz` preferred to `.tar.bz2`, `.tar.gz`, `.zip`), else the tag's source archive. GitHub's SHA-256 of an asset is checked after the download. |
| `git` | `url` (`https://`, `http://`, `git://`, or the absolute path of a local repository; required), `tag_pattern`, `branch`, `archive` | The tags of the repository (`git ls-remote`). The file is the tag's source archive: GitHub, GitLab, and Codeberg archives are known; other hosts need `archive`. With `branch`, the newest commit of that branch is the release (version `git.<12 digits of the commit>`). |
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
- With `--events`, each package is a `step` event (`custom/<id>`) and a
  `summary` event ends the run.

`git ls-remote` runs with the URL after `--`, without prompts
(`GIT_TERMINAL_PROMPT=0`), only over Git's file, git, http, and https
transports, and is stopped after a minute. GitHub answers 60 API requests an
hour without a token; alfs-next sends none, so a long list of `github` sources
may need a second run an hour later (`git` sources do not use the API).

## Planned

The recipe format is the first part of a larger import: the next steps detect
the build system of a downloaded release (Meson, CMake, Autotools, Python) to
fill in `commands`, read its dependencies and map them to book and custom
packages, add the custom packages to the menu, and fetch the dependencies of
network-bound builds (Cargo, Go, npm) ahead of the offline build.
