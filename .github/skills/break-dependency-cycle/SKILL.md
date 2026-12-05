---
name: break-dependency-cycle
description: Keringő függőségek feloldása a rules/cycle_breakers.toml bővítésével és a DependencyResolver tesztelésével.
---
# Keringő függőség feloldása (Cycle Breaker)

Használd ezt a munkafolyamatot, ha a `./build/alfs-builder plan` futtatása körkörös függőség miatt hibával áll le két csomag között.

## Lépések
1. **Kör és pass-1 csomag azonosítása:** Határozd meg, melyik csomagot (`before`) kell minimális funkcionalitással előbb lefordítani a másik (`target`) előtt.
2. **`rules/cycle_breakers.toml` bővítése:** Adj hozzá egy új `[[break]]` blokkot a meglévő séma szerint:
   ```toml
   [[break]]
   target = "blfs:<celcsomag>"
   before = "blfs:<elofeltetel>"
   pass1_id = "blfs:<elofeltetel>-pass1"
   extra_configure_flags = ["-D<kapcsolo>=disabled"]
   ```
   *(Ha nincs szükség extra configure flagre, hagyd üresen: `extra_configure_flags = []`.)*
3. **Függőségfeloldó ellenőrzése (`src/parser/DependencyResolver.cpp`):** Győződj meg róla, hogy az `extra_configure_flags` megfelelően injektálódik a `pass1` csomag parancsaiba.
4. **Tesztelés:** Adj hozzá egy tesztesetet a `tests/test_resolver.cpp` fájlhoz, és futtasd:
   ```bash
   cmake --build build --parallel && ctest --test-dir build --output-on-failure
   ```
