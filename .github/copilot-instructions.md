# alfs-next – GitHub Copilot Projekt Utasítások

Az `alfs-next` egy C++20 alapú parancssori eszköz, amely LFS, MLFS, BLFS, GLFS és SLFS DocBook könyvekből csomagokat és függőségeket old fel egy `build-plan.json` tervbe, majd azt Bubblewrap (`bwrap`) izolált névterekben végrehajtja, és előállítja az `alfs-rootfs.tar.zst` telepíthető lemezképet.

## 1. Technológiai stack, GCC és build rendszer
- **Fordító és szabvány:** **GCC (`g++`, C++20 mód: `-std=c++20`)** Linux környezetben. Ne használj MSVC- vagy Clang-specifikus kiterjesztéseket (`#pragma comment`, `__declspec`, stb.); támaszkodj a szabványos C++20 és POSIX API-kra.
- **Figyelmeztetések és kódminőség:** A kódnak **GCC figyelmeztetésmentesen** (`-Wall -Wextra -Wpedantic`) kell fordulnia. Ne hagyj nem használt paramétereket, előjel-eltéréses összehasonlításokat (`-Wsign-compare`) vagy hiányzó `return` ágakat.
- **Build rendszer:** CMake 3.20+. A `third_party/` könyvtárban található vendored függőségeket (FTXUI, nlohmann/json, toml++) **tilos módosítani**.
- **Kötelező ellenőrzési parancsok** minden változtatás után:
  ```bash
  cmake -S . -B build -DCMAKE_CXX_COMPILER=g++
  cmake --build build --parallel
  ctest --test-dir build --output-on-failure
  ```
- **Coding Standard és Dokumentáció:** Kövesd a `.github/instructions/cpp-coding-standard.instructions.md` előírásait. **Minden új vagy módosított függvényt és metódust kötelező Doxygen (`/// @brief`, `@param`, `@return`, `@throws`) kommenttel ellátni.**
- **Külső futásidejű függőségek:** Git, OpenSSL, libcurl, `bwrap` (Bubblewrap), `tar`, `zstd`.

## 2. Modul-architektúra és réteghatárok
- `include/alfs/core/` & `src/core/` (`DistroConfig`, `BuildPlan`, `PackageNode`, `BookSource`, `ExecContext`): Alapvető adatstruktúrák és szerializáció. **Nem függhet** sem a `parser`, sem a `runner`, sem a `tui` rétegtől.
- `include/alfs/parser/` & `src/parser/` (`BookLoader`, `BookLoaderFactory`, `BookPolicy` leszármazottak, `EntityResolver`, `DependencyResolver`, `HostRequirements`, `BookFetcher`): XML feldolgozás, könyvspecifikus szabályok, függőségi gráf és ciklusfeloldás (`rules/cycle_breakers.toml`).
- `include/alfs/runner/` & `src/runner/` (`NamespaceJail`, `Executor`): Bubblewrap izoláció, chroot környezet, forrásfájl életciklus, rendszerkonfigurációk generálása, `--resume` checkpointok, `.tar.zst` csomagolás.
- `include/alfs/tui/` & `src/tui/` (`ConfigMenu`): FTXUI alapú interaktív terminálos konfigurátor és csomagválasztó.

## 3. Domain-specifikus invariánsok (Soha ne sértsd meg!)
1. **Offline build lépések:** A `NamespaceJail` `--unshare-all` (beleértve a hálózatot) és `--disable-userns` kapcsolókkal futtatja a `bwrap`-ot. Minden forrásfájlt és checksumot a fordítás megkezdése előtt kell letölteni és ellenőrizni.
2. **Végrehajtási kontextusok (`core::ExecContext`):**
   - `HostCrossUser`: Host `/` csak olvasható (`--ro-bind / /`), kizárólag `rootfs_dir` írható (`--bind`), `LFS` változó exportálva, és **nem** tölti be a `/etc/profile.d/*.sh` fájlokat.
   - `ChrootRoot` (`--uid 0 --gid 0`) és `ChrootUnprivileged` (`--uid 65534 --gid 65534`): `rootfs_dir` kötve `/` alá (`--bind`), `/proc`, `/dev`, ro `/sys`, `/tmp`, `/run`, `/dev/shm` mountolva, és minden lépés előtt beolvassa az olvasható `/etc/profile.d/*.sh` szkripteket.
3. **Tiszta munkakönyvtár:** A `version-check.sh` futtatásának mindig ideiglenes könyvtárban kell történnie, hogy a fordító melléktermékei (`a.out`) ne kerüljenek a projekt gyökerébe.
4. **Biztonságos `--resume`:** A `logs/build-state.json` csak pontos `build-plan.json`, `rootfs_dir`, `sources_dir` és `run_tests` egyezés esetén ugorhat át lépéseket; eltérés esetén vissza kell utasítani a folytatást.
