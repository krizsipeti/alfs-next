---
applyTo: "src/parser/**,include/alfs/parser/**,rules/**"
---
# Parser, BookPolicy és DependencyResolver szabályok

- **Profilok és Multilib:** Támogasd mind a 7 profilt (`lfs`, `mlfs`, `blfs-lfs`, `blfs-mlfs`, `glfs`, `slfs-lfs`, `slfs-mlfs`). Az `mlfs`, `glfs` és `*-mlfs` profilok a külön klónozott `books/mlfs` (`--branch multilib`) könyvtárat használják az alaprendszerhez.
- **Csomagazonosítók formátuma:** Minden csomaghivatkozás könyv-előtaggal rendelkezik (pl. `blfs:mesa`, `glfs:mesa`, `lfs:gcc`).
- **Policy-alapú bővítés:** Könyvspecifikus kivételeket a `BookPolicy` leszármazottakban (`LfsPolicy`, `MlfsPolicy`, `BlfsPolicy`, `GlfsPolicy`, `SlfsPolicy`) és a `BookLoaderFactory`-ban kezelj, ne központi `if/else` láncokkal.
- **Tervezési (`plan`) hibakezelés:**
  - Hiányzó kötelező függőség vagy kétértelmű hivatkozás esetén a tervezésnek hibával kell leállnia.
  - Futtatható parancsokkal rendelkező, nem-csomag szekciókat ütemezni kell, ha ki vannak választva vagy hivatkozik rájuk egy csomag.
  - Futtatható parancsok nélküli szekciókra mutató hivatkozásokat warninggal kell naplózni, és nem szabad ütemezni.
- **Ciklusfeloldás (`rules/cycle_breakers.toml`):** Függőségi hurkokat kizárólag a `[[break]]` bejegyzésekkel törj meg (`target`, `before`, `pass1_id` `-pass1` utótaggal, opcionális `extra_configure_flags` tömb). Ne hardkódolj csomagneveket a C++ gráfbejáróba.
- **Beágyazott host check:** A `BuildPlan`-be mindig ágyazd be az adott LFS/MLFS könyv pontos `version-check.sh` szkriptjét és a könyvek git revízióit.
