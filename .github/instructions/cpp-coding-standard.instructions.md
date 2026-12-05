---
applyTo: "include/alfs/**,src/**,tests/**"
---
# C++20 Coding Standard és Dokumentációs Szabályok (`alfs-next`)

Minden új vagy módosított C++ fejléc- (`.hpp`) és forrásfájlban (`.cpp`) szigorúan tartsd be az alábbi formázási, elnevezési, nyelvi és dokumentációs szabványokat.

## 1. Elnevezési konvenciók (Naming Conventions)
- **Névterek:** Kisbetűs, mappaszerkezetet tükröző névterek (`alfs::core`, `alfs::parser`, `alfs::runner`, `alfs::tui`).
- **Típusok (`class`, `struct`, `enum class`):** `PascalCase` (pl. `DistroConfig`, `PackageNode`, `NamespaceJail`, `ExecContext`).
- **Függvények és metódusok:** `snake_case` (pl. `execute_plan`, `run_in_context`, `save_configuration`).
- **Lokális változók és paraméterek:** `snake_case` (pl. `rootfs_dir`, `selected_index`, `env_preamble`).
- **Osztály/struktúra adattagok:**
  - Privát/védett osztály-adattagok: `snake_case_` záró aláhúzással (pl. `opts_`, `jail_`, `rootfs_dir_`).
  - Publikus adatstruktúrák (`struct`) mezői: `snake_case` aláhúzás nélkül (pl. `BuildOptions::run_tests`, `PackageNode::node_id`).
- **Konstansok és `constexpr` értékek:** `kPascalCase` előtaggal (pl. `kMcBlue`, `kMcCyan`, `kDefaultTimeout`).
- **Fájlnevek:**
  - Osztályt definiáló fájlok: `PascalCase.hpp` / `PascalCase.cpp` (pl. `Executor.hpp`, `ConfigMenu.cpp`).
  - Teszt- és segédfájlok: `snake_case.cpp` / `snake_case.hpp` (pl. `test_sandbox.cpp`, `test_chroot_environment.hpp`).

## 2. Formázás és fájlstruktúra
- **Header guard:** Minden `.hpp` fájl első sora `#pragma once`.
- **Include sorrend:**
  1. Saját megfelelő header (`.cpp` fájlokban, pl. `#include "alfs/runner/NamespaceJail.hpp"`).
  2. Projekt belső headerek (`#include "alfs/..."`).
  3. Külső könyvtárak (`#include <ftxui/...>`, stb.).
  4. C++ standard könyvtár (`#include <filesystem>`, `#include <string>`, stb.).
  5. POSIX / rendszer headerek (`#include <unistd.h>`, `#include <sys/wait.h>`).
- **Kapcsos zárójelek (Allman stílus):** A nyitó `{` mindig új sorba kerül függvényeknél, osztályoknál, ciklusoknál és feltételes elágazásoknál.
- **Behúzás:** 4 szóköz (tabulátor tilos).
- **Belső segédfüggvények:** Fájl-lokális segédfüggvényeket és konstansokat `.cpp` fájlokban névtelen névtérbe (`namespace { ... }`) helyezz, ne `static` kulcsszóval.

## 3. Modern C++20 irányelvek
- **Memóriakezelés:** Szigorú RAII. Nyers `new` és `delete` használata tilos; használj érték-szemantikát, `std::unique_ptr`-t vagy standard konténereket.
- **Fájlrendszer és karakterláncok:** Használj `std::filesystem::path`-ot útvonalakhoz, `std::string_view`-t csak olvasható string paraméterekhez, és `std::from_chars`-ot számkonverzióhoz.
- **Konstans-helyesség (`const` correctness):** Minden olyan tagfüggvényt, amely nem módosítja az objektum állapotát, jelölj `const`-tal; az egyparaméteres konstruktorokat pedig `explicit`-tel.
- **Hibakezelés:** Rendszer- és futásidejű hibáknál dobj beszédes `std::runtime_error` kivételt, vagy használj `std::error_code`-ot ott, ahol a hiba várható vezérlési ág (pl. fájl létezésének ellenőrzése).
- **GCC (`g++` / `libstdc++`) kompatibilitás:**
  - Kerüld a nem szabványos GCC kiterjesztéseket (pl. GNU statement expressions `({ ... })`, változó hosszúságú tömbök / VLA), hogy a kód `-std=c++20 -Wpedantic` mellett is hiba- és figyelmeztetésmentes maradjon.
  - Fejlécek (`.hpp`) esetén mindig explicit módon include-olj minden használt standard típust (pl. `<cstdint>`, `<string>`, `<vector>`, `<filesystem>`), ne támaszkodj a `libstdc++` tranzitív include-jaira (amelyek GCC verzióváltáskor eltörhetnek).
  - Nem használt, de interfész által megkövetelt paramétereknél használj C++17/20 `[[maybe_unused]]` attribútumot `(void)param;` helyett.
  - Ha a visszatérési érték figyelmen kívül hagyása kritikus hibát okozhat (pl. folyamat kilépési kódja, konfiguráció validálása), jelöld a metódust `[[nodiscard]]` attribútummal.


## 4. Kötelező függvény- és típusdokumentáció (Doxygen)
**Minden új vagy módosított függvényhez, metódushoz, osztályhoz és nem triviális struktúrához kötelező dokumentációs kommentet (`///`) írni!**

### Szabályok a dokumentáció elhelyezésére:
- **Publikus és védett API (`.hpp` fájlokban):** Minden osztály-, struktúra-, enum- és metódus-deklaráció fölé kötelező a teljes Doxygen blokk.
- **Privát metódusok és fájl-lokális segédfüggvények (`.cpp` fájlokban):** A definíció fölé kötelező a rövid, tömör leírás (`/// @brief ...`) és a paraméterek/mellékhatások dokumentálása.
- **Tilos az üres/sablonos komment:** A leírásnak a függvény **célját, szerződését (pre/post-condition), mellékhatásait** (pl. fájlrendszer-módosítás, kivételek) kell rögzítenie, nem a függvénynév szóról szóra történő megismétlését.

### Kötelező Doxygen sablon:
```cpp
/// @brief Rövid, egy-két mondatos összefoglaló a függvény céljáról és mellékhatásairól.
///
/// @param param_nev A paraméter szerepe, elvárt formátuma vagy érvényességi tartománya.
/// @return A visszatérési érték jelentése (pl. kilépési kód, sikeresség).
/// @throws std::runtime_error Mikor és milyen hiba esetén dob kivételt (ha releváns).
```

### Példa a projekt stílusában:
```cpp
/// @brief Végrehajt egy shell szkriptet izolált Bubblewrap (bwrap) névtérben.
///
/// A megadott ExecContext alapján beállítja a fájlrendszer-kötéseket (host read-only
/// vagy chroot bind), a jogosultságokat (UID/GID), valamint chroot módban betölti
/// az /etc/profile.d/*.sh környezeti szkripteket.
///
/// @param context A végrehajtási környezet típusa (HostCrossUser, ChrootRoot, ChrootUnprivileged).
/// @param script A futtatandó POSIX/Bash parancssorozat.
/// @param env Extra környezeti változók kulcs-érték párjai.
/// @param workdir A sandboxon belüli munkakönyvtár elérési útja.
/// @param env_preamble Opcionális környezet-előkészítő parancsok HostCrossUser lépésekhez.
/// @return A futtatott folyamat kilépési kódja (0 siker esetén), vagy -1, ha nem normálisan lépett ki.
/// @throws std::runtime_error Ha a fork() vagy a waitpid() rendszerhívás sikertelen.
int run_in_context(
    core::ExecContext context,
    const std::string &script,
    const std::map<std::string, std::string> &env,
    const std::filesystem::path &workdir,
    const std::string &env_preamble = "") const;
```

