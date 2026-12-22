---
name: break-dependency-cycle
description: Resolve circular package dependencies by adding two-pass rules to rules/cycle_breakers.toml and verifying DependencyResolver.
---
# Breaking Circular Dependencies (Cycle Breaker)

Use this workflow when `./build/alfs-builder plan` fails with a hard dependency cycle error, or warns `Dependency cycle relaxed` where the book prescribes a two-pass build.

## Steps

1. **Identify the Cycle and Pass-1 Package:**
   - Inspect the cycle trace reported by `DependencyResolver::resolve` (e.g., `Hard dependency cycle detected!`).
   - Determine which prerequisite package (`before`) must be built first with minimal functionality before the dependent package (`target`).

2. **Add a Rule to `rules/cycle_breakers.toml`:**
   - Append a new `[[break]]` table following the repository schema:
     ```toml
     [[break]]
     target = "blfs:<target-package>"
     before = "blfs:<prerequisite-package>"
     pass1_id = "blfs:<prerequisite-package>-pass1"
     configure_flags = ["--disable-<feature>"]
     meson_flags = ["-D<feature>=disabled"]
     cmake_flags = ["-D<FEATURE>=OFF"]
     extra_configure_flags = ["<legacy-fallback-flag>"]
     ```
   - Use `configure_flags` for autotools `./configure`, `meson_flags` for `meson setup`, and `cmake_flags` for CMake configuration.
   - `extra_configure_flags` remains supported as a backward-compatible fallback when the detected tool's specific list is absent or empty. Tool-specific flags take precedence.
   - Omit unused flag keys; leave all flag lists empty if the pass-1 build needs no additional options.
   - Always use explicit book-prefixed node IDs (e.g., `blfs:`, `glfs:`, `slfs:`).
   - For a longer cycle (for example the soft cycle reported as `Dependency cycle relaxed`), add `via = ["blfs:<middle>", ...]` listing the packages from `before` to `target` in order; each link must be an enabled edge, and only `target` is redirected to the pass-1 node (see the `blfs:gdk-pixbuf` rule).

3. **Verify Graph & Hash Integration (`src/parser/DependencyResolverCycles.cpp`):**
   - The rule is applied in `DependencyResolver::Resolution::apply_cycle_breaker`; ensure it splits `before` into `pass1_id` (`pass = 1`), strips the cyclic edge to `target`, clears recommended/optional dependencies on the pass-1 node, and records `resolved_dependencies` accurately so content-addressed node hashes remain deterministic.

4. **Add Regression Test and Run CTest:**
   - Add a test case covering the cycle rule in `tests/test_resolver.cpp`.
   - Build and run the full test suite:
     ```bash
     cmake --build build --parallel "$(nproc)" && ctest --test-dir build --output-on-failure
     ```
     Run the configure step from `.github/copilot-instructions.md` first if `build/` is not configured or CMake files changed.
