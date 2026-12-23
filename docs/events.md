# Machine-readable events (`--events`)

[Back to the README](../README.md)

`alfs-builder --events <path|fd:N> <command> ...` writes JSON Lines while the
command runs: one JSON object per line, never interleaved. Give the option
before the subcommand. A path is created or appended to; `fd:N` writes to an
inherited descriptor (the menu passes a pipe as `fd:3`). If the reader goes
away, events are dropped and the command continues. An unusable target is a
fatal error (exit code 1).

Every event has these fields:

| Field | Meaning |
| --- | --- |
| `v` | Schema version, currently `1`; raised only for incompatible changes |
| `event` | Event type (below) |
| `time_ms` | Unix time in milliseconds |

| `event` | Fields | Written |
| --- | --- | --- |
| `started` | `command`, `argv` (the full argument vector), `pid`, `version` (the alfs-next version, as `--version` prints it) | Before the command runs |
| `message` | `level` (`info`, `warning`, `error`), `text` | For messages meant for the user; a fatal error is an `error` message |
| `step` | `id` (stable within the command), `label`, `status` (`running`, `ok`, `warning`, `failed`, `skipped`), `detail` | When a unit of work changes state; `doctor` writes one per host check (`<feature>/<label>`) and an always-`ok` one per hardware item (`hardware/cpu`, `hardware/memory`, `hardware/<path>`), `fetch` one per book (`book/<NAME>`), `check` one for the script (`host-requirements/<BOOK>`), `plan` one per phase (`fetch`, `books`, `resolve`, `host-setup`, `write`), `custom-update` one per tracked package (`custom/<id>`: `running` while its releases are read, then `ok` with the locked or newest version, or `failed` with the reason), `custom-add` one for the added package (`custom/<id>`: `running`, then `ok` with the version and build system, or `failed` with the reason), and `image` one per phase (`stage`, `initramfs`, `partitions`, `filesystem`, `bootloader`, `qcow2`; not in a dry run) |
| `progress` | `done`, `total`, `node_id`, `step`, `elapsed_seconds`, optional `eta_seconds` | Units done out of the total: `fetch` counts books (`step` `fetch`, `node_id` the book); `prefetch` counts artifacts (`node_id` the file, `step` `prefetch`, or `failed` when it could not be provided); `pack` counts packages (`step` `pack`); `build` writes its progress (packages, current step, SBU-based ETA) when a package starts or ends and when its step changes |
| `summary` | `title`, `items` (array of `label`/`value` objects), `warnings` (array of strings) | Once, near the end, with the result of the command; `plan` writes its totals and warnings, `prefetch` its counts (also when artifacts failed, as warnings), `image` the output, boot mode, size, and file size, `pack` the package count, directory, and total size, `installed` one item per package (`Target` first), `files` the counts and size, `owner` one item per owning package, `remove` the packages, dependents, orphans, and count (title `Removal preview` with `--dry-run`, warnings for forced blockers), `add` the packages to build or record with their versions, `custom-update` the file, the lock, and its counts (title `Custom package releases`, with `--check` `Custom package release check`; one warning per failed package, per file that changed upstream, per release without the files of its recipe's `build` system, per release that declares new dependencies, and per archive that could not be read), and `custom-add` the package, version, source, build system, dependency counts, file, and lock (title `Custom package added`, with `--dry-run` `Custom package preview` without the lock; one warning per note about the release) |
| `build_status` | `report`: `distro_name`, `profile`, `target_arch`, `init_system`, `checkpoint_exists`, `host_requirements_passed`, `bootstrap_completed`, `chroot_setup_completed`, `system_config_completed`, `total`, `skip_count`, `build_count`, `rebuild_count`, `total_estimated_sbu`, `remaining_estimated_sbu`, `total_estimated_disk_mb`, `remaining_estimated_disk_mb`, `next_node` (empty when nothing is left), `nodes` (array of `id`, `name`, `action` (`skip`, `build`, `rebuild`), `reasons`, and for grouped recipes `completed_units`, `total_units`) | Once, by `status`, after the text report |
| `build_report` | `report`: `distro_name`, `profile`, `target_arch`, `init_system`, `measured_sbu_seconds` (0 before the baseline is measured), `completed_count`, `total_count`, `total_elapsed_seconds`, `total_estimated_sbu`, `total_actual_sbu`, `total_estimated_disk_mb`, `total_actual_disk_mb`, `max_peak_rss_kb`, `max_peak_rss_node`, `nodes` and `slowest_nodes` (arrays of `id`, `name`, `status` (`completed`, `failed`, `building`, `pending`), `estimated_sbu`, `actual_sbu`, `elapsed_seconds`, `estimated_disk_mb`, `actual_disk_delta_mb`, `peak_rss_kb`); a measurement that is not available is `null` | Once, by `report`, after the text report |
| `finished` | `exit_code`, `status` (`ok` or `failed`) | Last, with the exit code the process returns |

`build` also writes:

| `event` | Fields | Written |
| --- | --- | --- |
| `build_started` | `rootfs`, `log_dir` (absolute), `resume`, `dry_run`, `estimated_disk_mb`, `nodes` (array of `id`, `name`, `estimated_sbu`, and `status` from the checkpoint: `completed`, `failed`, or empty) | Once, before the first package |
| `package_started` | `node_id`, `name`, `estimated_sbu`, `log` (package log path) | When a package starts |
| `package_finished` | `node_id`, `name`, `estimated_sbu`, `seconds`, `sbu` (measured), `log`, optional `peak_rss_kb`, `disk_delta_mb`, `rootfs_mb` | When a package is built and installed |
| `package_failed` | the fields of `package_finished`, `stopped` (true when a stop request interrupted it), and for a source failure `phase` (`sources`) and `error` (the reason) | When a package fails, also when its sources cannot be prepared |
| `package_skipped` | `node_id`, `name`, `estimated_sbu`, and from the earlier run that built it (`previous`: true) `seconds`, `sbu`, `log`, optional `peak_rss_kb`, `disk_delta_mb` | When `--resume` skips a completed package |
| `build_stopped` | `reason` (`break-at`, `stop-after-package`, or `interrupted`), `node_id` (the package that runs next on `--resume`), `log_dir` | When the build stops early |

Readers must ignore event types and fields they do not know. A command
killed by a signal writes no `finished` event; the reader takes the outcome
from the process status. Standard output and error are not repeated as
events.

```sh
./build/alfs-builder --events doctor-events.jsonl doctor --all
```
