# alfs-next – GitHub Copilot Project Instructions

`alfs-next` is a C++20 command-line automation tool that resolves packages and dependencies from LFS, MLFS, BLFS, GLFS, and SLFS DocBook repositories into a content-addressed `build-plan/` directory, executes the plan inside isolated Bubblewrap (`bwrap`) namespaces, and packages the resulting root filesystem into `alfs-rootfs.tar.zst`.

## 1. Technology Stack, GCC, and Build System
- **Compiler & Standard:** **GCC (`g++`, C++20 mode: `-std=c++20`)** on Linux. Do not use MSVC- or Clang-specific extensions (`#pragma comment`, `__declspec`, etc.); rely strictly on standard C++20 and POSIX APIs.
- **Warnings & Code Quality:** All code must compile cleanly under **GCC with `-Wall -Wextra -Wpedantic`** without warnings. Avoid unused parameters, signed/unsigned comparison mismatches (`-Wsign-compare`), or missing return paths.
- **Build System:** CMake 3.20+. **Never modify** vendored dependencies in `third_party/` (FTXUI, nlohmann/json, toml++, pugixml, CLI11, libarchive, zlib, bzip2, xz, zstd, bubblewrap); they are pinned git submodules built by CMake.
- **Mandatory Verification Commands** after every code change:
  ```bash
  cmake -S . -B build -DCMAKE_CXX_COMPILER=g++
  cmake --build build --parallel
  ctest --test-dir build --output-on-failure
  ```
- **Coding Standard & Documentation:** Follow `.github/instructions/cpp-coding-standard.instructions.md`. **Every new or modified function, method, class, and non-trivial struct must include English Doxygen (`/// @brief`, `@param`, `@return`, `@throws`) documentation.**
- **External Runtime Dependencies:** OpenSSL and libcurl (linked; every download uses `HttpDownload`/libcurl, never the `curl` program), the bundled static libarchive/zlib/libbz2/liblzma/zstd (`cmake/BundledArchive.cmake`, `ALFS_BUNDLED_ARCHIVE`), plus the host programs listed in `HostTools::host_tool_requirements()` and checked by `alfs-builder doctor` (Bubblewrap, bash, Git, image tools). Bubblewrap itself is bundled: `third_party/bubblewrap` is built by `cmake/Bubblewrap.cmake` as `libexec/alfs-next/bwrap` (never set-user-ID; `ALFS_BUNDLED_BWRAP=OFF` uses the system copy), and every sandbox run resolves the program with `bubblewrap_program_path()` (`$ALFS_BWRAP`, then the bundled copy, then `PATH`). Tests that fake `bwrap` must set `ALFS_BWRAP` to their shim. The rootless ownership recorder `libalfs_chown_shim.so` is built from `src/runner/chown_shim.c` with the project and located by `ownership_recorder_path()`; never compile code at run time. Keep the requirement table, `doctor`, and README in sync when adding an external program.

## 2. Module Architecture & Dependency Direction
- `include/alfs/core/` & `src/core/` (`DistroConfig`, `BuildPlan`, `PackageNode`, `BookSource`, `ExecContext`): Core data models, SHA-256 node hashing, and serialization. **Must not depend** on `parser`, `runner`, or `tui`.
- `include/alfs/parser/` & `src/parser/` (`BookLoader`, `BookLoaderFactory`, `BookPolicy` subclasses, `EntityResolver`, `DependencyResolver`, `HostRequirements`, `BookFetcher`): XML/DocBook parsing, book-specific policies, dependency graph resolution, and cycle breaking (`rules/cycle_breakers.toml`). Focused internal modules include DocBook traversal/XInclude expansion, artifact/material extraction and grouped-package splitting, and Chapter 4/7 bootstrap setup extraction.
- `include/alfs/runner/` & `src/runner/` (`NamespaceJail`, `Executor`, `BuildStatus`, `BuildReport`): Bubblewrap isolation, chroot environment setup, source archive lifecycle, system configuration generation, incremental `--resume` checkpoints, build-progress inspection, actual-versus-estimated SBU and rootfs disk-delta reports, and `.tar.zst` packaging.
- `include/alfs/tui/` & `src/tui/` (`ConfigMenu`, `PackageBrowserState`): FTXUI-based interactive terminal configurator and its independently testable package-tree, navigation, filtering, selection, and dependency-closure state.

## 3. Domain-Specific Invariants (Never Violate!)
1. **Offline Build Steps:** `NamespaceJail` executes `bwrap` with `--unshare-all` (disabling network access) and `--disable-userns`. Immediately before each non-skipped package enters the sandbox, its source archives and patches must be restored from a verified cache or downloaded and checksum-verified. A package skipped by `--resume` must not fetch or copy its artifacts. For packages with a primary archive, extract it into `sources/`, explicitly enter its extracted source directory before package commands, then return to `sources/` and remove that extracted directory after success; preserve it on failure. Self-extracting grouped recipes remain responsible for their own extraction.
2. **Execution Contexts (`core::ExecContext`):**
   - `HostCrossUser`: Host `/` is mounted read-only (`--ro-bind / /`), `rootfs_dir` is writable (`--bind`), `/tmp` and `/dev/shm` are writable tmpfs mounts, and an external working directory is bound when needed. `LFS` is exported, and host `/etc/profile.d/*.sh` scripts are **never** sourced.
   - `ChrootRoot` (`--uid 0 --gid 0`) and `ChrootUnprivileged` (`--uid 65534 --gid 65534`): `rootfs_dir` is bound to `/`, `/proc`, `/dev`, read-only `/sys`, `/tmp`, `/run`, and `/dev/shm` are mounted, and readable `/etc/profile.d/*.sh` scripts are sourced before every command.
3. **Clean Working Directory:** `version-check.sh` must always execute inside a temporary directory so compiler artifacts (`a.out`) never pollute the project or caller working directory.
4. **Content-Addressed Plan & Safe `--resume`:**
   - Plans are stored as a directory (`build-plan/manifest.json` + ordered `nodes/NNNN-<node_id>.json` files), where each node is content-addressed by a SHA-256 hash of its build inputs independent of ordinal position.
   - `logs/build-state.json` (schema v7) tracks per-package and grouped-subpackage SHA-256 hashes, status, and `run_tests` settings. Global `rootfs_dir`, `sources_dir`, `profile`, `target_arch`, and `init_system` must match to resume; changed packages and their transitive dependents rebuild by default unless `--no-cascade` is set.
