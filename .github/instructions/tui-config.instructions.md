---
applyTo: "src/tui/**,include/alfs/tui/**,src/core/Config.cpp,include/alfs/core/Config.hpp,distro.example.toml"
---
# Config (`DistroConfig`) és FTXUI TUI (`ConfigMenu`) szabályok

- **Teljes szinkronitás:** Új konfigurációs opció bevezetésekor egyszerre frissítsd:
  1. `core::DistroConfig` (`include/alfs/core/Config.hpp` és `src/core/Config.cpp`)
  2. `distro.example.toml` (a megfelelő szekcióban: `[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`, `[selection]`)
  3. `ConfigMenu::run` (`src/tui/ConfigMenu.cpp`) a megfelelő almenüben (`Distribution`, `System & Locale (Ch. 8-9)`, `Kernel & Storage (Ch. 10)`, `Build`, vagy `Dependencies`), beleértve a `save_configuration` validációját is.
- **FTXUI vizuális konvenciók (`ConfigMenu.cpp`):**
  - Tartsd meg a Midnight Commander ihletésű színpalettát és segédfüggvényeket (`kMcBlue`, `kMcCyan`, `kMcBorder`, `mc_menu_entry`, `mc_input_option`, `mc_checkbox_option`, `mc_radiobox_option`, `render_input_row`).
  - Az `lfs:` és `mlfs:` csomagok `[BASE]` jelöléssel jelennek meg és nem kapcsolhatók ki a menüből (`selected_set`-ből szűrve vannak).
- **Git higiénia:** A `distro.toml` helyi konfiguráció (`.gitignore`-ban van), **soha ne commitold**, csak a `distro.example.toml`-t módosítsd.
