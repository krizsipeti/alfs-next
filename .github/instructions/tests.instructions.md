---
applyTo: "tests/**"
---
# CTest és egységteszt szabályok

- Minden új funkcióhoz és bugfixhez írj célzott tesztet a `tests/` könyvtárba, és regisztráld a `tests/CMakeLists.txt`-ben.
- Kövesd a meglévő tesztfájlok felosztását:
  - `test_config.cpp` – `DistroConfig` TOML parsing és validáció
  - `test_book_order.cpp` – Könyvsorrend és profil-alapú alaprendszer
  - `test_resolver.cpp` – Függőségfeloldás, hiányzó/kétértelmű csomagok, `cycle_breakers.toml`
  - `test_host_requirements.cpp` – `version-check.sh` kinyerés és ideiglenes könyvtáras futtatás
  - `test_bootstrap.cpp` & `test_chroot_environment.hpp` – Ch. 4 és Ch. 7 környezet előkészítése
  - `test_sandbox.cpp` – `NamespaceJail` névtér- és `ExecContext` ellenőrzés
  - `test_source_lifecycle.cpp` – Kicsomagolás, siker utáni törlés, hiba utáni megőrzés
  - `test_resume.cpp` – `logs/build-state.json` checkpointok és grouped recipe újrapróbálás
  - `test_artifact.cpp` – `.tar.zst` generálás és `ALFS-BUILD.json` ellenőrzése
- A teszteknek izolált ideiglenes könyvtárakban (`std::filesystem::temp_directory_path()`) kell futniuk, és takarítaniuk kell maguk után.
