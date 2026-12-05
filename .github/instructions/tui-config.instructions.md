---
applyTo: "src/tui/**,include/alfs/tui/**,src/core/Config.cpp,include/alfs/core/Config.hpp,distro.example.toml"
---
# DistroConfig and FTXUI ConfigMenu Guidelines

- **End-to-End Synchronization:** Whenever adding or modifying a configuration option, update all of the following together:
  1. `core::DistroConfig` (`include/alfs/core/Config.hpp` and `src/core/Config.cpp`) with English Doxygen comments.
  2. `distro.example.toml` (under the matching section: `[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`, or `[selection]`).
  3. `ConfigMenu::run` (`src/tui/ConfigMenu.cpp`) under the corresponding settings submenu (`Distribution`, `System & Locale (Ch. 8-9)`, `Kernel & Storage (Ch. 10)`, `Build`, or `Dependencies`), including validation in `save_configuration`.
- **FTXUI Visual Conventions (`ConfigMenu.cpp`):**
  - Preserve the Midnight Commander color palette and styling helpers (`kMcBlue`, `kMcCyan`, `kMcBorder`, `mc_menu_entry`, `mc_input_option`, `mc_checkbox_option`, `mc_radiobox_option`, `render_input_row`).
  - Base profile packages (`lfs:` and `mlfs:`) must appear with `[BASE]` markers and remain non-toggleable in the package browser.
- **Git Hygiene:** `distro.toml` is a local git-ignored file; **never commit it**—only update `distro.example.toml`.
