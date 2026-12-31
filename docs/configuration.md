# Configure and create a build plan

[Back to the README](../README.md)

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
content, its lock of upstream releases (see [Custom packages](custom-packages.md)), and the `blfs_overlay` pages), `distro_hash` (the same hash with the
`custom_file` setting and its content left out; the `blfs_overlay` pages and the
kernel lock input still count as part of it, so editing those is reported as
`distro.toml changed`), `custom_hash` (the custom
packages file and its lock alone), `rule_files`, and `rules_hash` (their paths and contents), so the
menu can tell when a saved plan no longer matches its inputs — and name
separately whether `distro.toml` or the custom packages changed. Plans saved
by older alfs-next releases record only `config_hash` and keep the older
wording: a change of the custom packages alone, or of both together, is named
as a change of `distro.toml`:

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

## Settings edited in the menu and `distro.toml`

init system, parallel job count, and whether to run package test suites. The
profile-selected LFS or MLFS base is included automatically; the book tabs
select additional content. Package menus follow the book's part and chapter
titles, with package titles shown as selectable entries; grouped sections such
as Xorg Input Drivers appear as nested menus. The top navigation provides
one base-book tab, `1:LFS` or `1:MLFS` after the selected base system, then
`2:BLFS` through `5:CUSTOM`, a dedicated `6:SETTINGS` tab, and a `7:COMMANDS`
tab (see [Run commands from the menu](menu.md)); `1`–`5` / `F1`–`F5` switch to a book,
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

`[distro].target_arch` is `x86_64`, `i686`, or `i586`; a 32-bit target needs
a profile on the LFS base (`lfs`, `blfs-lfs`, or `slfs-lfs`), because MLFS is
x86_64 only. `[distro].target_cpu` names a CPU preset (Settings -> Profile &
Books -> Target CPU): the menu then offers only the target architectures that
processor runs, and the `safe` and `aggressive` optimization presets add its
`-march` flags. `[distro].cpu_preset_paths` adds preset files of your own.
With a target CPU or a 32-bit architecture, `plan` also adapts a few book
commands to the target processor (`rules/arch_rules.toml`). See
[CPU presets](cpu-presets.md) for the shipped presets, the file format, those
book changes, and what `build` checks on the host.

Generate a plan directory (the default output is `build-plan/`). It contains a

## Generate the plan

`manifest.json` with global profile, architecture, init-system, book revision,
and host-check metadata, plus one ordered JSON file per build node under `nodes/`.
Node files are individually content-addressed by SHA-256 build inputs, so
inserting a package does not change hashes of existing packages. The plan
includes all profile-selected LFS or MLFS base steps in book order, records
checked-out book revisions, and resolves selected add-on packages and their dependencies. Missing required
dependencies and ambiguous references stop planning with an error. Identified
non-package sections with executable commands are scheduled when selected or
referenced by a package. The LFS and MLFS "Cleaning up" pages
(`ch-tools-cleanup` after Chapter 7 and `ch-system-cleanup` after Chapter 8)
are the exception: they are part of the base system (see
[Optimization, chroot setup, and resume](execution.md#optimization-chroot-setup-and-resume)).
References to sections without executable commands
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
commands run. The script runs in a Bubblewrap sandbox that sees the host
read-only and has no network (also under `check`), in a temporary directory
that keeps its compiler output, including `a.out`, out of the project and
caller's working directory.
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
source checkout), `share/alfs-next/rules`, and, only for a program run from the
CMake build directory it was built in (`build/alfs-builder` and the tests,
wherever that directory is), the source tree it was built from. An installed
`alfs-builder` never reads the source tree, so rules missing from a package
are an error instead of a silent fallback to a checkout;
`-DALFS_SOURCE_TREE_RULES=OFF` drops that fallback altogether and keeps the
source and build paths out of the binaries. So `plan` run from a separate work directory, such as the menu's
project directory, still uses the shipped rules; the manifest records the
absolute paths. When no cycle-breaker rules file is found, `plan` and `add`
stop instead of producing a plan without its pass-1 nodes and book corrections.
The generated-plan summary includes total estimated SBU and installed disk
space parsed from package documentation. SBU values are relative build units,
not wall-clock durations.

## Which book commands a plan runs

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

## Kernel version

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
the tarball's SHA-256 from the series' `sha256sums.asc`. The PGP signature of
that file is not checked: the checksum is only as trustworthy as the HTTPS
connection to kernel.org, so compare the recorded `sha256` with the signed
file yourself when that matters. The result goes to `alfs-versions.lock` next
to `distro.toml`:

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

## Kernel options the packages ask for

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

## Users, passwords, and sudo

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
