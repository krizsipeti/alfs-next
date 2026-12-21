---
applyTo: "tests/**/*"
paths:
  - "tests/**/*"
---
# CTest and Unit Testing Guidelines

- Add a targeted unit test in `tests/` and register it in `tests/CMakeLists.txt` for every new feature or regression fix.
- Tests build with `-Wall -Wextra -Wpedantic` like the code under test (only `-Wno-missing-field-initializers`, for partial designated initializers of fixtures); keep the build free of warnings.
- Check conditions with `alfs::test::require(condition, message)` from `tests/TestSupport.hpp` (it throws `<file>:<line>: <message>`); do not define another local `require`. A check that needs a host feature the machine lacks (user extended attributes, an unprivileged mount namespace, a supplementary group) calls `alfs::test::skip_check(reason)`, which prints `[SKIP] <reason>` and fails under `ALFS_TEST_REQUIRE_ALL=1`; a test that cannot run at all returns `alfs::test::kSkipExitCode` (77), which CTest reports as skipped.
- `tests/CMakeLists.txt` gives every test a 300-second `TIMEOUT`, `SKIP_RETURN_CODE 77`, and the label `unit`, or `sandbox` for the tests listed in `alfs_sandbox_tests` because they start Bubblewrap; add a new sandbox test to that list.
- Never synchronize with a fixed sleep: wait for an observable signal (an output line such as `trapped`, a process visible in `/proc`) with a generous deadline, so slow sanitizer builds and parallel runs do not flake.
- Look for a running process with `alfs::test::process_running_with` (`TestSupport.hpp`), never by reading `/proc/<pid>/cmdline` with `std::ifstream`: a process that exits during the read makes it throw (`ESRCH`).
- Do not signal a `/bin/sh -c` job right after it starts to test a stop: dash (Ubuntu's `/bin/sh`, so CI's) catches `SIGINT` and then execs the last command, and a `SIGINT` arriving just before that exec is lost (about 1 in 100 runs). Run the program directly (`{"sleep", "30"}`), or wait for an output line the script prints after `trap` first.
- Put a test in the file of its theme: `docs/tests.md` lists every test file and what it covers. Read it before adding a test file, and update its entry when the coverage changes.
- Execute all filesystem operations inside isolated temporary directories from `tests/TestTempDir.hpp`: `alfs::test::TempDir` (RAII, removed with read-only subdirectories made writable first), `make_temp_dir(stem)`, or `make_temp_file(stem, suffix)`. Their names come from `mkdtemp`/`mkstemps`, so parallel and repeated runs never collide; never build a temporary path from a fixed name, a PID, or a timestamp. Remove every directory before the test returns, after its last use (a passing `ctest` run leaves nothing in `/tmp`); `ALFS_KEEP_TEST_TMP=1` keeps `TempDir` directories for debugging.
- Share fixtures through the test headers instead of copying them: `TestBuildPlan.hpp` runs one-package plans through the `Executor` (`make_host_package`, `make_plan`, `run_plan`, `run_plan_with_options`, `run_quiet`, `create_source_archive`, `read_text`), and `TestHttpServer.hpp` has `ScriptedHttpServer`, a loopback HTTP server that answers scripted responses in order and records the request methods, paths, and User-Agents (a HEAD request gets the headers without the body).
- Keep prefetch tests fully offline: stage fixtures in a temporary `source_cache_dir`, run with `verify_only = true`, and never depend on outbound network access.
- Register CLI-level tests with `ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"` (the loop at the end of `tests/CMakeLists.txt` makes every such target depend on `alfs-builder`, so a test never runs a stale binary) and assert the exit code plus the subcommand's own summary output (for `prefetch`, the `[PREFETCH] Total: ...` line).
