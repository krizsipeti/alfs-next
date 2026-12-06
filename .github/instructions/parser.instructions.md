---
applyTo: "src/parser/**,include/alfs/parser/**,rules/**"
---
# Parser, BookPolicy, and DependencyResolver Guidelines

- **Profiles and Multilib Base:** Support all 7 profiles (`lfs`, `mlfs`, `blfs-lfs`, `blfs-mlfs`, `glfs`, `slfs-lfs`, `slfs-mlfs`). Profiles `mlfs`, `glfs`, and `*-mlfs` must use the dedicated `books/mlfs` (`--branch multilib`) checkout for the base system.
- **Book-Prefixed Node IDs:** Every package reference must resolve to a book-prefixed identifier (e.g., `blfs:mesa`, `glfs:mesa`, `lfs:gcc`).
- **Policy-Driven Extensions:** Implement book-specific parsing and context rules inside `BookPolicy` subclasses (`LfsPolicy`, `MlfsPolicy`, `BlfsPolicy`, `GlfsPolicy`, `SlfsPolicy`) via `BookLoaderFactory` instead of central `if/else` chains.
- **Planning (`plan`) Error Handling:**
  - Missing required dependencies or ambiguous unprefixed references must abort planning with an error.
  - Non-package sections containing executable commands must be scheduled when explicitly selected or referenced by a package.
  - References to sections without executable commands must be logged as warnings and excluded from scheduling.
- **Resolved Dependencies for Cascade Rebuilds:** Populate `PackageNode::resolved_dependencies` with all resolved direct hard and soft dependencies so `BuildPlan` node hashes and `Executor` cascade rebuilds remain accurate.
- **Cycle Breaking (`rules/cycle_breakers.toml`):** Break circular dependencies exclusively through `[[break]]` entries (`target`, `before`, `pass1_id` with `-pass1` suffix). Use `configure_flags` for autotools, `meson_flags` for Meson, and `cmake_flags` for CMake; `extra_configure_flags` remains the backward-compatible fallback when the matching tool-specific list is absent or empty. Never hardcode package names inside graph traversal algorithms.
- **Embedded Host Requirements & Revisions:** Always embed the active LFS or MLFS book's exact `version-check.sh` script and checked-out Git revisions in `BuildPlan`.
