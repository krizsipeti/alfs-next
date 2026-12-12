---
applyTo: "src/tui/**,include/alfs/tui/**,src/core/Config.cpp,include/alfs/core/Config.hpp,distro.example.toml"
---
# DistroConfig and FTXUI ConfigMenu Guidelines

- **End-to-End Synchronization:** Whenever adding or modifying a configuration option, update all of the following together:
  1. `core::DistroConfig` (`include/alfs/core/Config.hpp` and `src/core/Config.cpp`) with English Doxygen comments.
  2. `distro.example.toml` (under the matching section: `[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`, or `[selection]`).
  3. `ConfigMenu::run` (`src/tui/ConfigMenu.cpp`) under the corresponding settings submenu (`Distribution`, `System & Locale (Ch. 8-9)`, `Kernel & Storage (Ch. 10)`, `Build`, or `Dependencies`), including validation in `save_configuration`.
  4. Disk image settings in the `[image]` table must also remain synchronized across `DistroConfig`, `distro.example.toml`, the Disk Image TUI submenu, validation, and serialization.
- **FTXUI Visual Conventions (`ConfigMenu.cpp`):**
  - Preserve the Midnight Commander color palette and styling helpers (`kMcBlue`, `kMcCyan`, `kMcBorder`, `mc_menu_entry`, `mc_input_option`, `mc_checkbox_option`, `mc_radiobox_option`, `render_input_row`).
  - Base profile packages (`lfs:` and `mlfs:`) must appear with `[BASE]` markers and remain non-toggleable in the package browser.
- **Package Browser State:** Keep package-tree construction, folder navigation and breadcrumb restoration, search and selected-only filtering, explicit selection, `[BASE]` protection, display metadata, tab counts, and dependency closure in `PackageBrowserState` (`include/alfs/tui/PackageBrowserState.hpp` and `src/tui/PackageBrowserState.cpp`). `ConfigMenu.cpp` should only render FTXUI components and route input.
- **Package Browser Shortcuts:** Preserve `a`/`n` recursive non-base folder selection, `g` jump-to-package location, and `h`/`j`/`k`/`l`/`G` hierarchical navigation. The `?` package-info overlay must show direct dependencies, dependency paths from explicit selections, source and patch URLs, and remain scrollable without exiting the configurator.
- **Git Hygiene:** `distro.toml` is a local git-ignored file; **never commit it**—only update `distro.example.toml`.
- **Configuration Settings:** Keep `[books].custom_file` (with `1`–`6` book tabs including `6:CUSTOM`), `[dependencies].mta`, `[build].del_la_files`, `[build].track_files`, `[build].track_method`, `[build].package_format`, `[build].package_dir`, and optional `[system]` network overrides synchronized across `DistroConfig`, the example TOML, settings UI, validation, and serialization. Network values are optional and should only override generated LFS/MLFS placeholders when explicitly configured.
- **Source Location Settings:** Keep `[build].cache_dir` and `[build].source_cache_dir` as separate Build settings inputs (`Input(&cache_dir, ...)` and `Input(&source_cache_dir, "Optional local source cache dir", mc_input_option())`, both registered in `text_inputs`), and persist both in `save_configuration`. `cache_dir` is the persistent download cache written by `build`; `source_cache_dir` is the optional host directory of prefetched sources read before any download. The optional `[mirrors]` table (`DistroConfig::mirrors`, original URL prefixes mapped to replacement mirror prefixes) is hand-edited in `distro.toml` and round-tripped by `DistroConfig::load_from_file`/`save_to_file`; it must not be dropped on save and must not be exposed as a TUI text field.
- **Optimization Controls:** Keep `[build].optimize_preset` and custom `cflags`, `cxxflags`, `ldflags`, and `rustflags` synchronized across the config model, example TOML, Build settings UI, and validation. Preset changes populate flag inputs; editing any flag selects `custom`.
