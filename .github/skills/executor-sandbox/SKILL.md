---
name: executor-sandbox
description: Hibakeresés vagy fejlesztés a NamespaceJail (bwrap) sandboxban, chroot környezetben, forrás-életciklusban vagy a --resume állapotgépben.
---
# Executor és Sandbox munkafolyamat

Használd ezt a munkafolyamatot, ha egy csomag fordítása elbukik a `NamespaceJail`-ben, vagy a `--resume` / rendszerkonfiguráció nem várt módon viselkedik.

## Lépések
1. **Kontextus és izoláció ellenőrzése (`src/runner/NamespaceJail.cpp`):**
   - *HostCrossUser:* `--ro-bind / /`, írható `rootfs`, `LFS` exportálva, nincs `/etc/profile.d/*.sh` betöltés.
   - *ChrootRoot (`0:0`) / ChrootUnprivileged (`65534:65534`):* `rootfs` kötve `/` alá, `/proc`, `/dev`, ro `/sys`, `/tmp`, `/run`, `/dev/shm` mountolva, `/etc/profile.d/*.sh` beolvasva.
2. **Végrehajtási lépések (`src/runner/Executor.cpp`):**
   - *Előkészítés:* Embedded `version-check.sh` temp könyvtárban -> Ch. 4 könyvtárak -> Források letöltése és checksum validálása.
   - *Forrás életciklus:* Siker után a kicsomagolt munkakönyvtár törlődik a `sources_dir`-ből; hiba esetén megmarad.
   - *Kernel előtti lépések:* Ch. 9–10 rendszerfájlok létrehozása és a `distro.toml` `[system].kernel_config` felülírási logikája.
3. **Állapotkezelés (`logs/build-state.json`):** Grouped recipe esetén ellenőrizd, hogy `--resume` alatt csak a sikertelen csomag indul-e újra, a korábbi sikeres alcsomagok pedig kimaradnak-e.
4. **Tesztelés:** Reprodukáld és igazold a viselkedést a `tests/test_sandbox.cpp`, `tests/test_source_lifecycle.cpp` vagy `tests/test_resume.cpp` fájlokban.
