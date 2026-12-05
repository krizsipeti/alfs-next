---
name: add-config-option
description: Új konfigurációs mező end-to-end bevezetése a DistroConfig-ba, a distro.example.toml-ba és a ConfigMenu FTXUI felületébe.
---
# Új konfigurációs opció bevezetése (End-to-End)

Használd ezt a munkafolyamatot, ha új beállítást adsz a `distro.toml` valamelyik szekciójához (`[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`).

## Lépések
1. **Adatmodell (`include/alfs/core/Config.hpp`, `src/core/Config.cpp`):**
   - Vedd fel az új mezőt a `core::DistroConfig` struktúrába észszerű alapértelmezett értékkel, és implementáld a TOML beolvasást/mentést.
2. **Sablon frissítése (`distro.example.toml`):**
   - Add hozzá az új kulcsot kommentezett leírással a megfelelő szekcióhoz.
3. **FTXUI TUI integráció (`src/tui/ConfigMenu.cpp`):**
   - Hozz létre helyi állapotváltozót és FTXUI komponenst (`Input`, `Checkbox` vagy `Radiobox` a megfelelő `mc_*_option()` stílusokkal).
   - Add hozzá a megfelelő almenü konténeréhez (`distribution_page_content`, `system_page_content`, `kernel_page_content`, `build_page_content`, vagy `dependencies_page_content`) és a `render_input_row` megjelenítéshez.
   - Ha szöveges beviteli mező, vedd fel a `text_inputs` tömbbe is (hogy az `1-5` és `/` gyorsbillentyűk ne zavarják a gépelést).
   - Egészítsd ki a `save_configuration` lambdát validációval és a `config` mező frissítésével.
4. **BuildPlan / Executor bekötés (ha szükséges):**
   - Ha a terv végrehajtásához is kell az érték, frissítsd a `BuildPlan` és `Executor` osztályokat.
5. **Tesztelés (`tests/test_config.cpp`):**
   - Írj tesztet az új kulcs beolvasására, alapértelmezett értékére és hibás értékek elutasítására.
