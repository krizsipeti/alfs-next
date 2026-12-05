---
name: break-dependency-cycle
description: Resolve circular package dependencies by adding two-pass rules to rules/cycle_breakers.toml and verifying DependencyResolver.
---
# Breaking Circular Dependencies (Cycle Breaker)

Use this workflow when `./build/alfs-builder plan` fails with a hard dependency cycle error between two packages.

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
     extra_configure_flags = ["-D<feature>=disabled"]
     ```
   - Leave `extra_configure_flags = []` if no additional configure flags are required for the pass-1 bootstrap build.
   - Always use explicit book-prefixed node IDs (e.g., `blfs:`, `glfs:`, `slfs:`).

3. **Verify Graph & Hash Integration (`src/parser/DependencyResolver.cpp`):**
   - Ensure `DependencyResolver` splits `before` into `pass1_id` (`pass = 1`), strips the cyclic edge to `target`, clears recommended/optional dependencies on the pass-1 node, and records `resolved_dependencies` accurately so content-addressed node hashes remain deterministic.

4. **Add Regression Test and Run CTest:**
   - Add a test case covering the cycle rule in `tests/test_resolver.cpp`.
   - Build and run the full test suite:
     ```bash
     cmake --build build --parallel && ctest --test-dir build --output-on-failure
     ```
