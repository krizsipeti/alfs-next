# Run commands from the menu

[Back to the README](../README.md)

The `7:COMMANDS` tab runs `alfs-builder` subcommands without remembering their
options. It offers `fetch`, `custom-add`, `custom-update`, `check`, `doctor`,
`plan`, `prefetch`, `build`, `status`, `report`, `kernel-options`, `image`,
`pack`, `deploy`, `installed`, `files`, `owner`, `add`, and `remove`. The left column lists the commands; `Enter` opens the selected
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
selection. A successful `custom-add` or `custom-update` reloads the tabs the
same way, so a new recipe or a newly locked release shows in `5:CUSTOM` at
once. There the package inspector also shows a custom package's upstream
(`Upstream: github example/hello`), its locked release (`Locked: 2.4.1 (tag
v2.4.1), locked 2026-12-23`) or, in yellow, that `custom-update` must lock one
before `plan`, how it is built, and the dependencies the locked release
declares ([custom packages](custom-packages.md)). A command that reads the menu's `distro.toml` (`fetch`,
`check`, and `plan`) first checks the menu's unsaved settings; when the file
does not hold them, it asks: `s` saves them and runs, `r` runs with the file as
it is, `Esc` cancels. When `plan` succeeds, the output panel switches to its
summary (build steps, estimated SBU, disk space, profile, and a scrollable,
numbered list of the warnings; the footer shows which rows are visible, such
as `rows 14-26 of 47`); `Tab` switches between the summary and the
output. The command list marks the saved plan (the `--out` directory) as
`fresh`, `stale`, `unknown` (an older plan without input hashes), `missing`, or
`unreadable`, and the `plan` form lists why it is stale: `distro.toml changed`,
`the custom packages changed` (one reason each, so a change of both is named
twice), `rule files changed`, or a book
that moved to another commit, was fetched after the plan, or is gone; the
panel also shows the plan's totals.

## Workflow view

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

## Status and report views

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

## Save as default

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

## Run history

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

## Prefetch, image, and pack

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

## Installed packages: installed, files, owner, add, and remove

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

## Build from the menu

The `build` form shows the everyday options (`--plan`, `--rootfs`, `--jobs`,
`--test-level`, `--resume`, `--break-at`, `--offline`, `--verbose`); the rest
are under `Advanced options`, where `--source-cache-dir`, `--track-method`,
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
| Host tools | `doctor` (run in the background; for a plan of a 32-bit system, `i686` or `i586`, with its `ia32` checks too) reports a missing tool | `doctor` warns, or it failed and `--skip-tool-check` is set |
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
exclusive lock on the rootfs (a `flock` on the rootfs directory itself, which
the build steps cannot replace), so two builds never write the same rootfs; the
pre-flight reports the holder's pid, read from `/proc/locks`.
`deploy`, `image`, and `pack` take the same source-rootfs lock shared: they run
together, but not while a build, `add`, or `remove` changes the rootfs. A
`deploy` also takes an exclusive lock on its destination, so two deployments
cannot modify the same target concurrently.

The menu also edits the base profile, distribution name, target architecture,

## Target CPU picker

Settings -> Profile & Books -> Target CPU opens a picker of the
[CPU presets](cpu-presets.md). Its first row, `(generic)`, clears
`[distro].target_cpu`: the target architecture's generic processor, with no
CPU-specific flags. The presets follow, grouped by vendor and family: the
Generic group (the x86-64 psABI levels and the generic 32-bit processors)
first, the other vendors by name, and presets whose file names no vendor or
family last, under `(no vendor)` and `(no family)`. Families are ordered by
the year of their first model and models by year (a preset without a year
comes last in its family); vendor and family names group regardless of case.
Each heading counts its presets, and each model row shows its year, its name,
and the architectures it runs (`x86_64/i686`). Presets from
`[distro].cpu_preset_paths` are marked with their file (`user: my-cpus.toml`),
one that replaces a shipped preset with the same ID also with
`replaces shipped`, and the current target CPU with `[current]`.

Typing filters the list: every word must occur, ignoring case, in a preset's
ID, name, vendor, family, `march`, or year (`netburst 2004`, `znver`,
`intel p6`), and `Backspace` edits the filter. The status line counts the
matches and the presets read from your files. `Up`/`Down`, `PgUp`/`PgDn`
(ten presets), `Home`/`End`, and the mouse wheel move the highlight over the
presets, skipping the headings, and it stays on its preset while the filter
changes as long as that preset matches. `Enter` stores the highlighted preset,
`Esc` cancels; the dialog keeps every other key, so `F10` does not save while
it is open.

The details of the highlighted preset show its ID, vendor, family, and year;
the architectures it runs, the preferred one first, and what happens to the
Target architecture row (`stays x86_64`, or `becomes i686 (now x86_64)` when
the CPU does not run the current one); its GCC flags (`-march`, `-mtune`,
extra flags) and its LLVM CPU when that differs from `-march`; the processor
family of the kernel (`Kernel CPU`: the preset's `kernel_cpu`, or `M686` and
`M586TSC` for an i686 and i586 kernel without one; an x86_64 kernel keeps its
settings, so the line says `unchanged` and names the preset's family for a
32-bit kernel); the optimization preset of the Build & Optimization page with
the `CFLAGS` and
`RUSTFLAGS` it results in for this CPU, computed as `plan` computes them, and
the Build page's note on them (`none` keeps the book's flags, `custom` uses its
own, and `native` gets a warning, because saving refuses it together with a
target CPU); its `isa` extensions and whether this host's
processor has them (from `/proc/cpuinfo`; for a preset whose extensions the
host lacks, the details say that a build on this host would fail, because a
build runs the programs it compiles, and `build` and `add` refuse it); and the
file it comes from. From 102 columns the details stand beside the list; on a
narrower terminal they stand below it, taking the rows a short filtered list
leaves, and `Tab` shows them over the whole dialog.

Picking a CPU that does not run the current architecture switches the Target
architecture row to the CPU's preferred one, and the optimization flags
follow the new CPU. When the architecture does not fit the profile's base
book (a 32-bit architecture with an MLFS-based profile), a warning under the
Target architecture row says why as soon as the CPU, the architecture, or the
base system makes the pair invalid, and saving refuses it until one of them
changes.
