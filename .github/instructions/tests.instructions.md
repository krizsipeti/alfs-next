---
applyTo: "tests/**"
---
# CTest and Unit Testing Guidelines

- Add a targeted unit test in `tests/` and register it in `tests/CMakeLists.txt` for every new feature or regression fix.
- Follow the existing thematic test organization:
  - `test_config.cpp` – `DistroConfig` TOML parsing, defaults, and round-trip serialization
  - `test_book_order.cpp` – Book traversal order, XInclude/entity expansion, and grouped recipes
  - `test_resolver.cpp` – Dependency resolution, missing/ambiguous references, `resolved_dependencies`, and `cycle_breakers.toml`
  - `test_host_requirements.cpp` – `version-check.sh` extraction and temporary-directory execution
  - `test_bootstrap.cpp` & `test_chroot_environment.hpp` – Chapter 4 and Chapter 7 setup extraction and chroot helpers
  - `test_sandbox.cpp` – `NamespaceJail` namespace isolation, HostCrossUser writable temporary mounts, and `ExecContext` flag verification
  - `test_source_lifecycle.cpp` – Source downloads, checksums, archive extraction/cleanup, and kernel/system config generation
  - `test_resume.cpp` – Content-addressed `build-plan/` directory serialization, `logs/build-state.json` schema v7 resume, cascade rebuilds (`--no-cascade`), and grouped-recipe retries
  - `test_status.cpp` – Build progress inspection, resume action previews, setup phases, and grouped-recipe unit progress
  - `test_report.cpp` – Build timing, rootfs disk deltas, SBU calibration, legacy checkpoint metrics, and slowest-node reports
  - `test_manifest.cpp` – Rootfs snapshot diffing, `PackageManifest` JSON serialization, `uninstall_package_manifest`, clean rebuilds, conflict warnings, and `files`/`owner` CLI subcommands
  - `test_package_export.cpp` – Binary package export (`tar.zst`, `deb`, `pacman`), `Executor` auto-export, and `pack` CLI subcommand
  - `test_prefetch.cpp` – `SourcePrefetcher` mirror resolution with upstream fallback, offline `source_cache_dir` restoration replacing corrupt files, `--verify-only` failure accounting, `file://` rejection without invoking `curl`, and the `prefetch` CLI exit status
  - `test_image.cpp` – disk size/format/boot parsing, newc initramfs structure, dry-run GPT layouts, and rootless GPT/ESP/ext4/ownership integration verified with `read_gpt`/`read_fat_file` (UEFI needs only e2fsprogs; hybrid also needs `grub-mkimage` and `boot.img`, and checks the embedded MBR boot code)
  - `test_disk_image.cpp` – CRC-32, mixed-endian GUIDs, GPT write/read with primary and backup tables, FAT32 long names, nested and multi-cluster directories, size limits, GRUB BIOS embedding with synthetic `boot.img`/`core.img`, and optional `blkid`/`partx` cross-checks
  - `test_artifact.cpp` – `.tar.zst` archive export, `ALFS-BUILD.json`, and `./sources` exclusion
  - `test_tui_state.cpp` – package hierarchy, navigation restoration, search/selected-only filtering, selection protection, tab counts, and dependency closure
- Execute all filesystem operations inside isolated temporary directories (`std::filesystem::temp_directory_path()`) and clean them up before test exit.
- Keep prefetch tests fully offline: stage fixtures in a temporary `source_cache_dir`, run with `verify_only = true`, and never depend on outbound network access.
- Register CLI-level tests with `ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"` and assert both the exit code and the `[PREFETCH] Total: ...` summary line.
