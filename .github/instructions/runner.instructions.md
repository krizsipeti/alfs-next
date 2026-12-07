---
applyTo: "src/runner/**,include/alfs/runner/**"
---
# Executor and NamespaceJail (Bubblewrap) Guidelines

- **Sandbox Isolation (`NamespaceJail::run_in_context`):**
  - Always pass `--unshare-all`, `--unshare-user`, `--disable-userns`, `--die-with-parent`, `--new-session`, and `--clearenv` to `bwrap`.
  - Execute commands via `/bin/bash --noprofile --norc -c` with `set -e` active.
  - In `HostCrossUser`, keep host `/` read-only and mount writable tmpfs filesystems at `/tmp` and `/dev/shm` before binding `rootfs_dir`; bind an external `workdir` after `/tmp` so temporary-rootfs builds remain writable.
- **Source Archive Lifecycle:**
  - Prepare and checksum-verify only the current non-skipped package's artifacts immediately before extracting its primary archive and entering `NamespaceJail`; keep `bwrap` network isolation unchanged.
  - When a node is skipped by `--resume`, do not fetch or copy its artifacts from the persistent source cache.
  - When one package has multiple missing artifacts, download them concurrently using at most four workers.
  - Extract single-package archives into `sources_dir`, explicitly `cd` into the extracted top-level directory before package commands, return to `sources/`, and **remove only that extracted directory upon successful build**.
  - **Retain the extracted source tree on failure** for post-mortem inspection.
  - An optional `BuildOptions::cache_dir` stores checksum-verified source archives and patches outside the rootfs for reuse across clean builds; invalid cached entries are evicted and downloaded again.
- **Chapters 9–10 System Configuration:** Immediately before `ch-bootable-kernel`, generate any missing configuration files (`/etc/hostname`, `/etc/hosts`, `/etc/locale.conf`, `/etc/vconsole.conf`, `/etc/os-release`, `/etc/lsb-release`, `/etc/profile`, `/etc/shells`, `/etc/inputrc`, `/etc/fstab`, `/etc/localtime`).
- **Kernel Configuration Override:** At build time, `distro.toml` `[system].kernel_config` overrides the value stored in `build-plan/manifest.json`. After `make mrproper`, copy the configured file to `.config` and run `make olddefconfig` (or run `make defconfig` when unconfigured).
- **Content-Addressed Resume & Cascade (`logs/build-state.json`, schema v7):**
  - Compare per-package `node_hash`, `status`, and `run_tests` against `logs/build-state.json`.
  - When `BuildOptions::cascade_rebuild` is `true`, transitively rebuild any downstream package whose `resolved_dependencies` contains a rebuilt node.
  - Within grouped recipes, skip unchanged completed subpackages prior to the first changed or failed unit, and rebuild from that unit onward.
- **Dry-Run Guarantee:** When `BuildOptions::dry_run` is `true`, print planned actions without modifying `rootfs_dir`, `logs/build-state.json`, or creating a `.tar.zst` archive.
- **Final Artifact:** The output `.tar.zst` archive must include `ALFS-BUILD.json` and **exclude** `./sources`.
- **Rootless Ownership Export:** `ChrootRoot` ownership changes are recorded in `logs/ownership-map.tsv`; apply surviving UID/GID mappings and target account names to POSIX tar headers without requiring host root privileges. Default unrecorded entries to `0/0`, and exclude `/sources` and `/tmp` mappings.
- **Libtool Archive Cleanup:** When `BuildOptions::del_la_files` is enabled, remove regular `.la` files beneath the target `/usr/lib` and `/usr/local/lib` after successful non-skipped chroot package builds, preserving files in `ImageMagick` subdirectories. The `build --del-la-files` flag enables the behavior.
- **Systemd Network Overrides:** Carry configured network-device, IP, gateway, DNS, and domain values into the plan. For systemd plans, replace known LFS/MLFS example placeholders in generated `.network` and `/etc/resolv.conf` files only; do not overwrite customized files that contain no placeholders.
- **Compiler Optimization:** `BuildOptions` optimization flags apply only to `ChrootRoot` and `ChrootUnprivileged` nodes not listed by node ID or XML ID in `rules/opt_blacklist.toml`. Never inject them into `HostCrossUser`. Hash the effective flags with node and resume-unit inputs, and use the same policy for `BuildStatus` previews. `--opt-blacklist` overrides the rule file for `build` and `status`.
- **Per-Package File Tracking & Clean Rebuilds (`PackageManifest`):** When `BuildOptions::track_files` is `true`, snapshot `rootfs` before and after chroot package builds (excluding `/sources` and `/tmp`, and after `.la` cleanup) and write `logs/manifests/<node-id>.json`. Before full rebuilds (`[REBUILD]`), remove obsolete files from the previous manifest via `uninstall_package_manifest` while protecting paths owned by other manifests, and emit `[WARN] File conflict` diagnostics when overwriting files tracked by another package.
- **Binary Package Export (`PackageExporter`):** When `BuildOptions::package_format` is not `PackageFormat::None` (requires `track_files`), export per-package `.tar.zst`, `.deb`, or `.pkg.tar.zst` archives into `BuildOptions::package_dir` using `PackageManifest` and rootless PAX/ustar tar ownership rewriting.
