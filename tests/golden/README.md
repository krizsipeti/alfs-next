# Plan golden test fixture

`tests/test_plan_golden.cpp` (CTest `PlanGoldenTest`) copies this directory to a
temporary one, runs `alfs-builder plan --config <case>.toml` there with the
rules of `rules/`, and compares the plan with `expected/<case>.json`:

| Case | Configuration | Covers |
|---|---|---|
| `lfs` | `lfs.toml` | The LFS book with SysV init |
| `blfs-lfs` | `blfs-lfs.toml` | LFS with systemd, BLFS packages, `overlay/`, and the kernel of `alfs-versions.lock` |

- `books/lfs/` and `books/blfs/` are miniature books: a few pages each, laid out
  and marked up like the real books (same file names, page IDs, and DocBook
  structure), each page there for a feature of the parser or the resolver.
- `overlay/` is a `[books].blfs_overlay` directory whose page replaces the
  book's `libidn2`.
- `expected/` holds the golden plans: the manifest without its digests and tool
  version, every node file with its node hash, and the lines `plan` printed.
  The run's paths read `@WORK@` and `@SOURCE@`, and multi-line strings are
  arrays of their lines.

When a change of the parser or the resolver changes a plan on purpose, rewrite
the golden files and read their diff before committing them:

```sh
ALFS_UPDATE_GOLDEN=1 ctest --test-dir build -R PlanGoldenTest
git diff tests/golden/expected
```
