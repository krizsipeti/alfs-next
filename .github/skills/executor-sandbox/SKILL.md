---
name: executor-sandbox
description: Debug or develop features in the Bubblewrap (bwrap) NamespaceJail sandbox, chroot setup, source archive lifecycle, or the content-addressed --resume state machine.
---
# Executor and Sandbox Workflow

Use this workflow when a package build fails inside `NamespaceJail`, or when `--resume`, dependency cascading, or system configuration generation behaves unexpectedly.

## Steps

1. **Verify Context and Isolation (`src/runner/NamespaceJail.cpp`):**
   - *HostCrossUser:* Confirm `--ro-bind / /`, writable `rootfs_dir`, an empty `/run` tmpfs mounted before the rootfs and working directory binds (it hides the sockets the host keeps there), exported `LFS`, and that host `/etc/profile.d/*.sh` scripts are **not** sourced.
   - *ChrootRoot (`0:0`) / ChrootUnprivileged (`65534:65534`):* Confirm `rootfs_dir` is bound to `/`, `/proc`, `/dev`, read-only `/sys`, `/tmp`, `/run`, and `/dev/shm` are mounted, and readable `/etc/profile.d/*.sh` scripts are sourced.
   - *Networked runs (`needs_network`, `[NET]`):* `--share-net` (live: no `--unshare-net`), the host's `resolv.conf`, and on Landlock ABI 6 kernels a scope that refuses connections to the host's abstract UNIX sockets (`EPERM`; sockets made inside the sandbox work). `bwrap: unable to keep the sandbox off the host's abstract UNIX sockets (Landlock)` in the package log means the scope could not be applied.
   - For staged targets, ensure `--unshare-all`, `--unshare-user`, `--disable-userns`, `--die-with-parent`, `--new-session`, and `--clearenv` are preserved. For live targets (`TargetMode::Live`), expect `--unshare-ipc`, `--unshare-pid`, `--unshare-net`, `--unshare-uts`, `--unshare-cgroup-try`, `--die-with-parent`, `--new-session`, and `--clearenv` without a user namespace, and `HostCrossUser` steps to be rejected.

2. **Inspect Execution Phases (`src/runner/Executor*.cpp`):** `Executor.cpp` validates the plan and starts an `Executor::PlanRun`; `ExecutorRun.cpp` holds the phases and per-node decisions, `ExecutorTarget.cpp` the host check, target preparation, chroot stage, system configuration, accounts, and kernel firmware, `ExecutorInstall.cpp` the real package installation (file tracking, manifests), `ExecutorPackageSession.cpp` the source tree, job environment, step scripts, and resume units, `ExecutorArtifacts.cpp` source preparation, `ExecutorCommands.cpp` command and script rewriting, `ExecutorSystemConfig.cpp` the Chapter 9–10 files, and `ExecutorExport.cpp` the rootfs archive.
   - *Preparation:* Embedded `version-check.sh` in a temporary directory -> Chapter 4 directory layout -> Just-in-time per-package source preparation -> SHA-256/MD5 checksum verification before entering the offline sandbox.
   - Prepare artifacts only after confirming the package will not be skipped by `--resume`; skipped packages must not fetch or copy cached sources.
   - Artifact lookup order: `BuildOptions::source_cache_dir` (prefetched host sources, restored only after checksum verification), then `BuildOptions::cache_dir` (persistent download cache across clean rootfs builds; invalid entries are evicted), then downloads that try `[mirrors]` URLs first and fall back to the upstream URL.
   - *Source Archive Lifecycle:* Single-package source directories are extracted into `sources_dir`, removed upon success, and retained on failure for inspection.
   - *Pre-Kernel System Setup:* Verify Chapter 9–10 file generation (`/etc/hostname`, `/etc/hosts`, `/etc/locale.conf`, `/etc/vconsole.conf`, `/etc/os-release`, `/etc/lsb-release`, `/etc/profile`, `/etc/shells`, `/etc/inputrc`, `/etc/fstab`, `/etc/localtime`) and `kernel_config` override handling (`make olddefconfig` vs. `make defconfig`) around `ch-bootable-kernel`.

3. **Check Incremental Resume & Cascade State (`logs/build-state.json`, schema v8; v7 is still read):**
   - Verify global environment invariants (`rootfs`, `sources`, `profile`, `target_arch`, `init_system`).
   - Confirm per-package `node_hash`, `status`, and `run_tests` comparisons, transitive dependent rebuilds (`rebuilt_nodes` unless `--no-cascade` is passed), and grouped-recipe subpackage resumption from the first changed or failed unit.

4. **Write Regression Tests and Verify:**
   - Reproduce and validate the behavior in `tests/test_sandbox.cpp`, `tests/test_source_trees.cpp`, `tests/test_package_environment.cpp`, `tests/test_system_config.cpp`, or `tests/test_resume.cpp`.
   - Build and run CTest:
     ```bash
     cmake --build build --parallel "$(nproc)" && ctest --test-dir build --output-on-failure
     ```
     Run the configure step from `.github/copilot-instructions.md` first if `build/` is not configured or CMake files changed.
