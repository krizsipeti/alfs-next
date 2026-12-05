---
applyTo: "src/runner/**,include/alfs/runner/**"
---
# Executor és NamespaceJail (Bubblewrap) szabályok

- **Sandbox (`NamespaceJail::run_in_context`):**
  - Mindig használd a `--unshare-all`, `--unshare-user`, `--disable-userns`, `--die-with-parent`, `--new-session` és `--clearenv` kapcsolókat.
  - A parancsokat `/bin/bash --noprofile --norc -c` alatt, `set -e` mellett futtasd.
- **Forráskód életciklus:**
  - Egycsomagos archívumokat a `sources_dir` alá kell kicsomagolni, ott lefordítani, és **sikeres build után törölni** a kicsomagolt munkakönyvtárat.
  - **Hiba esetén** a kicsomagolt forrásfát meg kell tartani diagnosztikához.
- **Chapters 9–10 konfigurációk:** Közvetlenül a `ch-bootable-kernel` előtt hozd létre a hiányzó fájlokat (`/etc/hostname`, `/etc/hosts`, `/etc/locale.conf`, `/etc/vconsole.conf`, `/etc/os-release`, `/etc/lsb-release`, `/etc/profile`, `/etc/shells`, `/etc/inputrc`, `/etc/fstab`, `/etc/localtime`).
- **Kernel konfiguráció:** Build időben a `distro.toml` `[system].kernel_config` értéke felülírja a `build-plan.json` beállítását. `make mrproper` után másold a `.config`-ot és futtass `make olddefconfig`-ot (vagy `make defconfig`-ot, ha nincs fájl).
- **Dry-run:** `BuildOptions::dry_run == true` esetén tilos módosítani a `rootfs_dir`-t, a `logs/build-state.json`-t vagy `.tar.zst` fájlt írni.
- **Végső csomagolás:** A generált `.tar.zst` archívumnak tartalmaznia kell az `ALFS-BUILD.json` manifestet, de **ki kell zárnia** a `sources` könyvtárat.
