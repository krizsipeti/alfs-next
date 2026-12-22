# Contributing to alfs-next

Thank you for helping. This page is the short version of the project's rules;
the binding details are in [`.github/copilot-instructions.md`](.github/copilot-instructions.md)
and [`.github/instructions/`](.github/instructions/), which apply to human
contributors as much as to coding assistants. GitHub Copilot reads them
directly; Claude Code reads them through [`CLAUDE.md`](CLAUDE.md) and the links
in `.claude/rules/` and `.claude/skills/`; Codex, Cursor, and the other agents
that follow the AGENTS.md standard read [`AGENTS.md`](AGENTS.md), a link to the
same file, and the skill links in `.agents/skills/`. Edit only the files under
`.github/` and run `.github/scripts/check-agent-rules.py`, which CI runs too, to
check that every agent still sees the same rules. A service that loads no
instruction file by itself, such as Arena's Agent Mode, needs to be told: start
the task with "Read AGENTS.md first and follow it."

## Get the source and build

```sh
git clone --recurse-submodules https://github.com/krizsipeti/alfs-next.git
cd alfs-next
cmake -S . -B build                 # RelWithDebInfo unless you choose otherwise
cmake --build build --parallel "$(nproc)"
ctest --test-dir build --output-on-failure
```

You need GCC 13 or newer or Clang 17 or newer (CI uses GCC 15 and 16 and
Clang 21), CMake 3.20 or newer, and the OpenSSL, libcurl, and libxcrypt
development files; see [docs/installation.md](docs/installation.md). The
libraries in `third_party/` are pinned submodules: never change them in this
repository. Use a separate build directory for each other configuration (the
CI configurations are also CMake presets, which need CMake 3.25 or newer, see
[Tests](#tests)), for example:

```sh
cmake --workflow --preset debug-asan-ubsan
cmake -S . -B build-clang -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
```

Useful CMake options: `-DBUILD_TESTS=OFF` skips the tests,
`-DALFS_BUNDLED_ARCHIVE=OFF` and `-DALFS_BUNDLED_BWRAP=OFF` use the system
libarchive and `bwrap`, and `-DALFS_SOURCE_TREE_RULES=OFF` keeps the source
tree path out of the binaries (see
[docs/configuration.md](docs/configuration.md#generate-the-plan)).

## Tests

Every new feature and every regression fix gets a test in `tests/`,
registered in `tests/CMakeLists.txt`, and listed in the test catalog,
[`docs/tests.md`](docs/tests.md); the rules for writing tests are in
[`.github/instructions/tests.instructions.md`](.github/instructions/tests.instructions.md).
Tests run offline, inside temporary directories from `tests/TestTempDir.hpp`,
and leave nothing behind. The sandbox tests need unprivileged user namespaces;
`./build/alfs-builder doctor` tells whether the host allows them. Run one test
with `ctest --test-dir build -R <name> --output-on-failure`; `ctest -LE sandbox`
skips the tests that need Bubblewrap. A test program runs its cases through
`alfs::test::CaseRunner`, which reports every failed case and runs only the
cases whose names contain an argument: `./build/tests/test_resume grouped`, or
`ALFS_TEST_FILTER=grouped ctest --test-dir build -R BuildResume`
(`--list` names the cases). Check with `alfs::test::require` from
`tests/TestSupport.hpp`; a check the host cannot run calls
`alfs::test::skip_check`, which fails under `ALFS_TEST_REQUIRE_ALL=1`.
`PlanGoldenTest` plans the miniature books of `tests/golden/` and compares the
plans with the golden files there; when a change of the parser or resolver
changes them on purpose, rewrite them with
`ALFS_UPDATE_GOLDEN=1 ctest --test-dir build -R PlanGoldenTest` and commit
them with the change after reading their diff.

The CI configurations are also CMake presets (CMake 3.25 or newer):

```sh
cmake --workflow --preset relwithdebinfo   # also: debug-asan-ubsan, tsan, clang, system-libs
```

The presets leave the generator to CMake. With its default, Unix Makefiles,
their build step compiles one file at a time; set `CMAKE_GENERATOR=Ninja` (as
CI builds) or `CMAKE_BUILD_PARALLEL_LEVEL="$(nproc)"` in the environment for a
parallel build.

## Formatting and static analysis

CI fails on any compiler warning in alfs-next's own code (it configures with
`-DALFS_WARNINGS_AS_ERRORS=ON`, as the presets do, which adds `-Werror` to our
targets but not to the bundled libraries), on a file `clang-format` 21 would
change, and on a clang-tidy finding:

```sh
clang-format-21 -i <changed .cpp/.hpp/.c files>
cmake -S . -B build -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build
.github/scripts/clang-tidy.sh build origin/main   # only the files changed since main
```

Given a base ref, the script checks the sources changed since it and, for a
changed header, the sources that read it in the last build of the tree, as
Ninja's deps log records them; so build the tree at your commit first. It checks
every source when a `.clang-tidy` file or the script changed, or when a header
changed and the tree has no Ninja deps log. `LIST_ONLY=1` prints the selection
without running clang-tidy.

`.clang-format` and `.clang-tidy` are the source of truth for layout and
naming. A `NOLINT` names its check and says why.

## Coding standards in short

- C++20 with standard library and POSIX APIs only, no compiler extensions;
  C17 only for the `LD_PRELOAD` shim
  ([C++](.github/instructions/cpp-coding-standard.instructions.md),
  [C](.github/instructions/c-coding-standard.instructions.md)).
- Layers are separate static libraries, `core` <- `parser` <- `runner` <-
  `tui`/`cli`; a layer never includes a layer above it.
- Every new or changed function, class, and non-trivial struct has an English
  Doxygen comment (`/// @brief`, `@param`, `@return`, `@throws`).
- Subcommand options are described once, in `src/core/CommandCatalog.cpp`
  (`CommandSpec`), and both the CLI and the menu use that description.
- Child processes go through `core::run_subprocess`; state files through
  `core::write_file_atomically`; files in a target through the root-confined
  helpers of `alfs/core/SafeFile.hpp`.
- Module-specific rules: [parser](.github/instructions/parser.instructions.md),
  [runner](.github/instructions/runner.instructions.md),
  [menu and configuration](.github/instructions/tui-config.instructions.md),
  [CLI](.github/instructions/cli.instructions.md),
  and the task guides in [`.github/skills/`](.github/skills/).
- Keep the documentation in step: `README.md` and `docs/*.md` for users,
  the instruction files for the design.

## Commits and pull requests

Write commit messages in English. The subject is imperative and says what the
change does for the user, without a trailing period ("Keep deploy off mounted
file systems and unmounted targets"); the body explains why, what was wrong
before, and how it was tested, wrapped at about 72 columns. Keep each commit
one logical change that builds and passes the tests. Pull requests go to
`main`; CI must pass. A pull request says how the change was tested: the
commands run with their results, and any check that could not run, with the
reason.

Security problems are not reported in public issues; see
[SECURITY.md](SECURITY.md).

## Source snapshots for review tools

`tools/combine.sh` writes the tracked text files of the checkout into one
numbered snapshot, or one per module, with a GitHub link for each file, for
pasting into review tools that cannot read the repository:

```sh
tools/combine.sh snapshot.txt                  # everything in one file
tools/combine.sh --split out/alfs              # out/alfs-core.txt, ...-tests-runner.txt, ...
tools/combine.sh --only runner runner.txt      # one category
tools/combine.sh --list-categories             # the categories of this checkout
tools/combine.sh --urls                        # only the GitHub links
```

`--no-comments` drops full-line comments and blank lines (line numbers stay
those of the file). The categories come from the directory layout
(`src/<module>`, `include/alfs/<module>`), and a test belongs to the module
that has a header or source matching its name (`tests/test_shell_text.cpp` ->
`ShellText.hpp` -> `tests-core`), or else to the highest layer whose headers
it includes (`tests/test_sandbox.cpp` -> `tests-runner`); new modules and
tests need no change to the script. The links point at the GitHub repository of
the `origin` remote; `GITHUB_OWNER`, `GITHUB_REPO`, `GITHUB_BRANCH`, and
`URL_FORMAT=raw` override them. `distro.toml` (which may hold password
hashes) is never included.
