# CPU presets

A CPU preset describes a processor a system can be built for: the target
architectures it runs and the compiler settings that suit it. Select one with
`[distro].target_cpu` in `distro.toml`, or in the menu under Settings ->
Profile & Books -> Target CPU, whose picker groups the presets by vendor and
family, filters them as you type, and shows each one's flags, the processor
family of its kernel, its extensions, and whether this host has them ([Target CPU picker](menu.md#target-cpu-picker)).
Without a target CPU, the system is built for the generic processor of
`target_arch`, as before.

## What a target CPU changes

- **Target architecture:** `target_arch` must be one of the architectures
  the processor runs. The menu lists only those, and switches to the
  preferred one when the CPU changes.
- **Optimization flags:** the `safe` (`-O2 -pipe`) and `aggressive`
  (`-O3 -pipe`) presets of `[build].optimize_preset` add the CPU's
  `-march`, `-mtune` (when it differs), and extra flags to `CFLAGS` and
  `CXXFLAGS`, and `-C target-cpu=<llvm_cpu>` to `RUSTFLAGS`. `none` keeps
  the book's flags (setting `CFLAGS` to only `-march` would drop
  autoconf's `-O2`), `custom` uses its flags as written, and `native`
  (the build host's processor) is refused together with a target CPU. The
  flags apply only to the chroot packages that are not in
  `rules/opt_blacklist.toml`, like every optimization preset.
- **Book commands:** the target's compilers default to the CPU: the book's
  GCC and BLFS's rebuild of it (`--with-arch` and `--with-tune`, on a 32-bit
  target `--with-arch-32` and `--with-tune-32`) and the Clang of BLFS and
  GLFS (a configuration file for its target triple). The few commands that
  would tune for the build host's processor are changed; see
  [Building for another processor](#building-for-another-processor).
- **Plan and resume:** `target_cpu` is part of the plan's configuration hash,
  so a saved plan becomes stale when it changes. The flags are part of the
  node hashes, so `build --resume` rebuilds the affected packages.

`plan` adapts the books to another processor (below), and `build` and `add`
build a plan only for a system this host can build: its `target_arch` must be
the host's architecture (`uname -m`), or `i686` or `i586` on an x86_64 host
([32-bit systems](#32-bit-systems)), and the host processor must have every
extension in the target CPU's `isa` list, because configure checks and test
suites run the code a build compiles. A dry run and `add --register` skip
these checks, and `plan` only warns, because its plan may be built on another
host. `plan` and `status` refuse a preset that does not exist, does not run
`target_arch`, or is combined with `native`.

## Building for another processor

A plan with a target CPU or a 32-bit `target_arch` (`i686`, `i586`) is built
for another processor than the build host's, so `plan` changes the few book
commands that would otherwise depend on the build host's processor. The
changes are rules in `rules/arch_rules.toml` (below); an x86_64 plan without
a target CPU keeps the books' commands unchanged.

- **Target architecture and profile:** `target_arch` is `x86_64`, `i686`, or
  `i586`. MLFS is an x86_64 multilib book, so a 32-bit target needs a profile
  on the LFS base (`lfs`, `blfs-lfs`, or `slfs-lfs`); `plan` refuses the MLFS
  profiles with one, and the menu says why under its Target architecture row
  as soon as the CPU, the architecture, or the base system makes the pair
  invalid, and refuses to save it.
- **Machine name on the build host:** the Chapter 4 to 6 commands run on the
  build host, whose `uname -m` reports `x86_64`. For a 32-bit target,
  `$(uname -m)` and `` `uname -m` `` in them become the target architecture:
  `LFS_TGT=i686-lfs-linux-gnu`, no `$LFS/lib64`, and the 32-bit branches of
  the book's `case` statements. Text in single quotes, comments, and
  here-documents stays as written, and the chroot commands keep
  `$(uname -m)`.
- **GCC:** the book's GCC (passes 1 and 2 and the final one) is configured
  with `--with-arch=<march>` and, when the preset sets `mtune`,
  `--with-tune=<mtune>`; without a preset the target architecture is the
  `-march`. So the temporary tools, which are built without the optimization
  flags, and the programs compiled later on the finished system default to
  the target processor. On a 32-bit target the flags are `--with-arch-32` and
  `--with-tune-32`, which set the default for 32-bit code only: there the
  final GCC also generates 64-bit code (the book's `--enable-targets=all`,
  for GRUB's 64-bit UEFI build), and a processor without a 64-bit mode, such
  as the Pentium 4 Northwood, would make every `-m64` compile fail, so 64-bit
  code keeps GCC's `x86-64` default. GCC's configure takes fewer names than
  `-march`: `[gcc_configure_names]` passes `alderlake` for `raptorlake` and
  `meteorlake`, and `arrowlake-s` for `lunarlake`, which make the same code.
  BLFS's GCC (`blfs:gcc`) gets the same flags, so rebuilding GCC keeps the
  default; it generates only 32-bit code on a 32-bit target.
- **Clang:** Clang's own default is `x86-64` on x86_64 and `pentium4`, which
  has SSE2, for every 32-bit x86 target. Besides the `clang.cfg` and
  `clang++.cfg` of the BLFS and GLFS LLVM pages, `blfs:llvm` and `glfs:llvm`
  write `/etc/clang/<triple>.cfg` with `-march=<march>` and, when the preset
  sets `mtune`, `-mtune=<mtune>`. Clang reads it for its default target
  triple, which the command takes from LLVM's own `config.guess` as LLVM's
  CMake does (`i686-pc-linux-gnu`, `i586-pc-linux-gnu`,
  `x86_64-unknown-linux-gnu`), so Clang defaults to the target processor like
  GCC. Code for another triple (`-m32`, `-m64`, `-target bpf`, GLFS's 32-bit
  LLVM) keeps Clang's default, and a `-march` on the command line still wins.
  The file is written before LLVM is built, so compiler-rt is compiled for
  the target processor too, except the i386 assembly of some integer to
  floating-point conversions (such as `__floatdidf`): it uses SSE2 whatever
  the processor and is linked only with `--rtlib=compiler-rt`, while the
  books' Clang uses libgcc.
- **GMP:** its configure tunes for the processor it runs on, the build
  host's, so it gets `--host=none-linux-gnu`, the book's advice for libraries
  that suit less capable processors. That builds GMP's generic C code, which
  is slower than its assembly; MPFR follows GMP's flags.
- **libffi:** the book's `--with-gcc-arch=native` becomes the target's
  `-march`.
- **QEMU:** on i586 the page's test for `i686` becomes one for `i586`, so it
  builds the i386 system emulator, not the x86_64 one, and on 32-bit x86 the
  `/usr/bin/qemu` link of its note points to `qemu-system-i386`, the emulator
  it built, not to a missing `qemu-system-i686`.
- **x86_64-only packages:** the binary JDK (`blfs:java`, `blfs:java-bin`) and
  `blfs:openjdk` build only for x86_64 (OpenJDK 25 has no 32-bit server or
  client JVM, and the book's binary JDK has no 32-bit build), and so does
  `slfs:obs-studio` (its browser plugin links the prebuilt x86_64 Chromium
  Embedded Framework). A package whose required dependencies lead to one
  cannot be built either, such as Apache Ant and FOP, which need a JDK.
  Selecting such a package, or one that requires it, stops `plan`; a
  recommended or optional dependency that is one is left out with a warning
  naming the package that stops it (for i686, LibreOffice is planned without
  its recommended Apache Ant).
- **Processor features:** some packages assume SSE2 (or a 64-bit processor)
  on 32-bit x86 whatever the target CPU, so a plan for a processor without
  them adapts the package or refuses it like an x86_64-only one. The target's
  features are the preset's `isa` and those of every processor of its
  architecture (`i586`: fpu, tsc, cx8; `i686`: also cmov; `x86_64`: also mmx,
  fxsr, sse, sse2, syscall, lm), so a 32-bit plan without a preset is for a
  Pentium or a Pentium Pro. An x86_64 plan without a target CPU is not checked.
  - Refused without SSE2: `blfs:rust` (the book builds Rust's i686 target,
    whose code needs SSE2) and so every package built with Rust or Cargo,
    Node.js (V8), LuaJIT, SpiderMonkey, Firefox, Thunderbird, SeaMonkey, and
    WebKitGTK; without SSE the Mupen64Plus components, without MMX Go
    (`slfs:go`). QtWebEngine (it needs a 64-bit Node.js), Dolphin, PCSX-Redux,
    and PCSX2 build only for x86_64, PCSX2 only with SSE4.1.
  - Adapted without SSE2: Xapian (`--disable-sse`), x264 (x87 floating point,
    and `--disable-asm` without SSE), Mesa (`-D sse2=false`), Go
    (`GO386=softfloat`), and Monero (`-D NO_AES=ON`: its `-maes` implies SSE2).
    NumPy below x86-64-v2 (`-Dcpu-baseline=none`) and OpenCV without SSE3
    (`-D CPU_BASELINE=DETECT`) would otherwise refuse to load. x265 gets the
    target's `-march` on i586 instead of its own `-march=i686`; Monero
    (`-D ARCH=default`) and PCSX2 (`-D DISABLE_ADVANCE_SIMD=ON`) give up
    `-march=native` for every target CPU; SpiderMonkey gets the
    `-msse2 -mfpmath=sse` its page asks for on 32-bit x86; and Qt 6's 32-bit
    workaround also runs on i586, with a blank before the flags it adds.
  - Unchanged: FFTW chooses its SSE2 and AVX code at run time, and Limine's
    x86-64 UEFI loader is compiled by Clang for that target.

`rules/arch_rules.toml` is read from the directory of the cycle-breaker rules
(`--rules`) and is part of the plan's rules hash. It holds four kinds of
entries:

| Entry | Keys | Effect |
|---|---|---|
| `[[configure]]` | `packages`, `flags`, optional `archs`, `isa`, `lacks_isa` | adds the flags to the first `./configure` call of each package, skipping flags it already has |
| `[[replace]]` | `packages`, `old`, `new`, optional `archs`, `isa`, `lacks_isa` | replaces `old` with `new` in every command of each package |
| `[[only]]` | `packages`, `archs` or `isa` (or both), `reason` | the packages build only for these architectures or only for processors with all these features, and so does every package whose required dependencies lead to one; `archs` is checked for every plan, `isa` for a plan for another processor |
| `[gcc_configure_names]` | `<name> = "<name>"` | a `-march` or `-mtune` name GCC's configure does not take, and the name to pass instead |

`flags` and `new` may hold `{arch}` (the target architecture), `{march}` and
`{mtune}` (the preset's; `{march}` is the target architecture without a
preset), and `{gcc_march}` and `{gcc_mtune}` (the same, translated through
`[gcc_configure_names]`). A flag or replacement whose placeholder has no
value is left out. `[[configure]]` and `[[replace]]` apply only to a plan
for another processor and, with `archs`, only when it names the plan's target
architecture; with `isa`, only when the target processor has every feature
named, and with `lacks_isa`, only when it lacks at least one. Features are
named like the flags of `/proc/cpuinfo` (`sse2`, `pni` for SSE3, `sse4_1`).
A replacement that keeps its `old` text and adds to it is not added again to
a command that already has it. `plan` warns when a planned package no longer
has what a rule changes, so a changed book page shows up. An unknown key,
placeholder, architecture, or malformed feature name is an error.

## 32-bit systems

An x86_64 host builds `i686` and `i586` systems: the cross-toolchain steps of
Chapters 5 and 6 run as x86_64 programs, the chroot steps from Chapter 7 on
as the target's 32-bit programs. A host of another architecture builds only
systems of its own.

- **Host:** the kernel must run 32-bit x86 programs (IA32 emulation:
  `CONFIG_IA32_EMULATION`, not turned off with the boot parameter
  `ia32_emulation=0`), and alfs-next must have been built with a C compiler
  that links 32-bit programs (`gcc-multilib` on Debian and Ubuntu;
  [installation](installation.md#requirements)), which builds the 32-bit
  preload libraries below. `alfs-builder doctor --feature ia32` checks both.
  `build` and `add` run the same checks for a 32-bit plan before they change
  anything (`--skip-tool-check` skips them) and refuse it in live mode, which
  would install into the running x86_64 system.
- **Personality:** chroot steps start with the `PER_LINUX32` personality, set
  right before Bubblewrap starts, so `uname -m`, `config.guess`, and the
  kernel's `make defconfig` see `i686`, as on a 32-bit machine. The sandbox
  is the same as for any staged build.
- **Ownership:** the rootless ownership recorder is loaded into the chroot's
  32-bit programs, so `ChrootRoot` steps of a 32-bit plan preload its 32-bit
  build, `lib32/libalfs_chown_shim.so`.
- **i586:** `PER_LINUX32` always reports `i686`, and glibc's configure picks
  its i686 code from that machine name. So the chroot steps of an `i586` plan
  also preload `lib32/libalfs_uname_shim.so`, which makes `uname()` report
  `i586` (from `ALFS_UNAME_MACHINE`). It reaches only programs that call
  `uname()` through the C library and keep the environment: a static
  program, a raw system call, or a command started with `env -i` still sees
  `i686`.
- **Kernel:** `plan` turns on the processor family of the target CPU's
  `kernel_cpu` key in the kernel's configuration, or `M686` for `i686` and
  `M586TSC` for `i586` without a target CPU, turns off `CONFIG_64BIT` and
  every other family, and turns on `CONFIG_HIGHMEM4G`, which the LFS book's
  kernel page asks of a 32-bit system: without it the kernel uses only about
  880 MB of RAM. These are kernel settings like the
  [options the packages ask for](configuration.md#kernel-options-the-packages-ask-for):
  the kernel build applies them after `make defconfig` or your
  `[system].kernel_config` (so they win over it), and `kernel-options` names
  the family. Linux 6.15
  removed the 486, generic 586, Core 2, and K8 families, so the Core
  processors get the Pentium M family and the AMD64 processors the Athlon's
  (`MK7`).
- **Images and packages:** `image` makes a BIOS image (GRUB `i386-pc`) of a
  32-bit system, because the x86_64 EFI loader cannot start a 32-bit kernel:
  the default hybrid layout becomes a BIOS one without an EFI system
  partition (with a note), and `--boot uefi` is refused. The root partition
  gets the x86 type of the Discoverable Partitions Specification. Binary
  `.deb` packages carry Debian's architecture `i386`.

## Shipped presets

`rules/cpu_presets/*.toml` (installed with the other rules) holds the
presets alfs-next ships: the x86-64 levels and generic 32-bit classes of
`generic.toml`, the Intel processors from the Pentium (1993) on in
`intel.toml`, and the AMD processors from the K5 (1996) on in `amd.toml`,
after Wikipedia's lists of [Intel](https://en.wikipedia.org/wiki/List_of_Intel_processors)
and [AMD](https://en.wikipedia.org/wiki/List_of_AMD_processors) processors.
Model numbers mix generations (a Ryzen 5 5500U is Zen 2, a Ryzen 7 7735U
Zen 3+, a Ryzen 5 7520U Zen 2), so look up your processor's codename when
its model is not named.

### Generic

| ID | Processor | Architectures | GCC flags |
|---|---|---|---|
| `x86-64-v1` | x86-64 baseline | x86_64 | `-march=x86-64` |
| `x86-64-v2` | SSE4.2, POPCNT | x86_64 | `-march=x86-64-v2` |
| `x86-64-v3` | AVX2, FMA, BMI2 | x86_64 | `-march=x86-64-v3` |
| `x86-64-v4` | AVX-512 | x86_64 | `-march=x86-64-v4` |
| `generic-i686-sse2` | Pentium 4 class | i686 | `-march=pentium4 -mtune=generic` |
| `generic-i686` | Pentium Pro class | i686 | `-march=i686 -mtune=generic` |
| `generic-i586` | Pentium class | i586 | `-march=i586` |

### Intel

| ID | Processors | Architectures | GCC flags |
|---|---|---|---|
| `intel-pentium` | Pentium (P5, P54C) | i586 | `-march=pentium` |
| `intel-pentium-mmx` | Pentium MMX (P55C, Tillamook) | i586 | `-march=pentium-mmx` |
| `intel-pentium-pro` | Pentium Pro | i686 | `-march=pentiumpro` |
| `intel-pentium2` | Pentium II, Celeron (Klamath, Deschutes, Mendocino) | i686 | `-march=pentium2` |
| `intel-pentium3` | Pentium III, Celeron (Katmai, Coppermine, Tualatin) | i686 | `-march=pentium3` |
| `intel-pentium4-willamette` | Pentium 4, Celeron (Willamette) | i686 | `-march=pentium4` |
| `intel-pentium4-northwood` | Pentium 4, Celeron, Pentium 4-M (Northwood) | i686 | `-march=pentium4` |
| `intel-pentium4-prescott` | Pentium 4, Celeron D without Intel 64 (Prescott) | i686 | `-march=prescott` |
| `intel-pentium4-64bit` | Pentium 4, Pentium D with Intel 64 (Prescott, Cedar Mill, Presler) | x86_64, i686 | `-march=nocona` |
| `intel-pentium-m` | Pentium M, Celeron M (Banias, Dothan) | i686 | `-march=pentium-m` |
| `intel-core-yonah` | Core Solo, Core Duo (Yonah) | i686 | `-march=prescott -mtune=pentium-m` |
| `intel-core2` | Core 2, Pentium Dual-Core, Celeron (Conroe, Merom, Allendale) | x86_64, i686 | `-march=core2` |
| `intel-core2-penryn` | Core 2 Duo, Core 2 Quad (Penryn, Wolfdale, Yorkfield) | x86_64, i686 | `-march=core2 -msse4.1` |
| `intel-nehalem` | Core i5, Core i7, Xeon 5500 (Nehalem) | x86_64, i686 | `-march=nehalem` |
| `intel-westmere` | Core i5, Core i7, Xeon 5600 (Westmere) | x86_64, i686 | `-march=westmere` |
| `intel-westmere-noaes` | Core i3, Pentium, Celeron (Westmere, without AES-NI) | x86_64, i686 | `-march=nehalem -mtune=westmere` |
| `intel-sandybridge` | Core 2nd gen, Xeon E3/E5 (Sandy Bridge) | x86_64, i686 | `-march=sandybridge` |
| `intel-ivybridge` | Core 3rd gen, Xeon E3/E5 v2 (Ivy Bridge) | x86_64, i686 | `-march=ivybridge` |
| `intel-sandybridge-noavx` | Pentium, Celeron (Sandy Bridge, Ivy Bridge, without AVX) | x86_64, i686 | `-march=nehalem -mtune=sandybridge` |
| `intel-haswell` | Core 4th gen, Xeon E3/E5 v3 (Haswell) | x86_64, i686 | `-march=haswell` |
| `intel-broadwell` | Core 5th gen, Core M, Xeon E5 v4 (Broadwell) | x86_64, i686 | `-march=broadwell` |
| `intel-haswell-noavx` | Pentium, Celeron (Haswell, Broadwell, without AVX) | x86_64, i686 | `-march=nehalem -mtune=haswell` |
| `intel-skylake` | Core 6th to 10th gen (Skylake, Kaby Lake, Coffee Lake, Comet Lake) | x86_64, i686 | `-march=skylake` |
| `intel-skylake-noavx` | Pentium Gold, Celeron (Skylake to Comet Lake, without AVX) | x86_64, i686 | `-march=nehalem -mtune=skylake` |
| `intel-skylake-avx512` | Xeon Scalable 1st gen, Core X (Skylake-SP, Skylake-X) | x86_64, i686 | `-march=skylake-avx512` |
| `intel-cascadelake` | Xeon Scalable 2nd gen, Core X 10th gen (Cascade Lake) | x86_64, i686 | `-march=cascadelake` |
| `intel-cooperlake` | Xeon Scalable 3rd gen for 4 and 8 sockets (Cooper Lake) | x86_64, i686 | `-march=cooperlake` |
| `intel-cannonlake` | Core i3-8121U (Cannon Lake) | x86_64, i686 | `-march=cannonlake` |
| `intel-icelake` | Core 10th gen G series (Ice Lake) | x86_64, i686 | `-march=icelake-client` |
| `intel-icelake-server` | Xeon Scalable 3rd gen, Xeon W-3300 (Ice Lake-SP) | x86_64, i686 | `-march=icelake-server` |
| `intel-tigerlake` | Core 11th gen for laptops (Tiger Lake) | x86_64, i686 | `-march=tigerlake` |
| `intel-rocketlake` | Core 11th gen for desktops (Rocket Lake) | x86_64, i686 | `-march=rocketlake` |
| `intel-alderlake` | Core 12th gen (Alder Lake) | x86_64, i686 | `-march=alderlake` |
| `intel-raptorlake` | Core 13th and 14th gen, Core 100U, 200U, 200H (Raptor Lake) | x86_64, i686 | `-march=raptorlake` |
| `intel-meteorlake` | Core Ultra Series 1, Core Ultra 200U (Meteor Lake, Arrow Lake-U) | x86_64, i686 | `-march=meteorlake` |
| `intel-arrowlake-s` | Core Ultra 200S and 200HX (Arrow Lake-S) | x86_64, i686 | `-march=arrowlake-s` |
| `intel-arrowlake` | Core Ultra 200H (Arrow Lake-H) | x86_64, i686 | `-march=arrowlake` |
| `intel-lunarlake` | Core Ultra 200V (Lunar Lake) | x86_64, i686 | `-march=lunarlake` |
| `intel-pantherlake` | Core Ultra Series 3 (Panther Lake) | x86_64, i686 | `-march=pantherlake` |
| `intel-sapphirerapids` | Xeon Scalable 4th and 5th gen (Sapphire Rapids, Emerald Rapids) | x86_64, i686 | `-march=sapphirerapids` |
| `intel-graniterapids` | Xeon 6 with P-cores (Granite Rapids) | x86_64, i686 | `-march=graniterapids` |
| `intel-sierraforest` | Xeon 6 with E-cores (Sierra Forest) | x86_64, i686 | `-march=sierraforest` |
| `intel-clearwaterforest` | Xeon 6+ with E-cores (Clearwater Forest) | x86_64, i686 | `-march=clearwaterforest` |
| `intel-atom-bonnell-32bit` | Atom N270, N280, Z500 series (Bonnell, 32-bit only) | i686 | `-march=bonnell` |
| `intel-atom-bonnell` | Atom 330, N450, D510, N2000, D2000 (Bonnell, Saltwell) | x86_64, i686 | `-march=bonnell` |
| `intel-atom-silvermont` | Atom, Celeron, Pentium (Bay Trail, Avoton, Cherry Trail, Braswell) | x86_64, i686 | `-march=silvermont` |
| `intel-atom-goldmont` | Atom, Celeron, Pentium (Apollo Lake, Denverton) | x86_64, i686 | `-march=goldmont` |
| `intel-atom-goldmont-plus` | Celeron, Pentium Silver (Gemini Lake) | x86_64, i686 | `-march=goldmont-plus` |
| `intel-atom-tremont` | Celeron, Pentium Silver, Atom x6000 (Jasper Lake, Elkhart Lake) | x86_64, i686 | `-march=tremont` |
| `intel-alderlake-n` | Processor N100, N200, N150, N250, Core i3-N305 (Alder Lake-N, Twin Lake) | x86_64, i686 | `-march=alderlake` |

### AMD

| ID | Processors | Architectures | GCC flags |
|---|---|---|---|
| `amd-k5` | K5 (SSA/5, 5k86) | i586 | `-march=i586` |
| `amd-k6` | K6 (Model 6, Little Foot) | i586 | `-march=k6` |
| `amd-k6-2` | K6-2 (Chomper, Chomper Extended) | i586 | `-march=k6-2` |
| `amd-k6-3` | K6-III, K6-2+, K6-III+ (Sharptooth) | i586 | `-march=k6-3` |
| `amd-athlon` | Athlon (Argon, Pluto, Orion) | i686 | `-march=athlon` |
| `amd-athlon-tbird` | Athlon, Duron (Thunderbird, Spitfire) | i686 | `-march=athlon-tbird` |
| `amd-athlon-xp` | Athlon XP/MP, Duron, Sempron (Palomino, Thoroughbred, Barton) | i686 | `-march=athlon-xp` |
| `amd-k8-32bit` | Sempron, Athlon XP-M without AMD64 (Paris, Dublin) | i686 | `-march=k8` |
| `amd-k8` | Athlon 64, Athlon 64 FX, Opteron, Sempron (K8 before revision E) | x86_64, i686 | `-march=k8` |
| `amd-k8-sse3` | Athlon 64 X2, Athlon 64, Opteron, Turion 64 (K8 with SSE3) | x86_64, i686 | `-march=k8-sse3` |
| `amd-k10` | Phenom, Phenom II, Athlon II, Opteron, A-Series Llano (K10) | x86_64, i686 | `-march=amdfam10` |
| `amd-bobcat` | E-Series, C-Series, G-Series (Bobcat: Ontario, Zacate) | x86_64, i686 | `-march=btver1` |
| `amd-jaguar` | A-Series, E-Series, Athlon (Jaguar, Puma: Kabini, Beema, Mullins) | x86_64, i686 | `-march=btver2` |
| `amd-bulldozer` | FX-4100 to FX-8150, Opteron 4200/6200 (Bulldozer) | x86_64, i686 | `-march=bdver1` |
| `amd-piledriver` | FX-4300 to FX-9590, A-Series (Piledriver: Vishera, Trinity) | x86_64, i686 | `-march=bdver2` |
| `amd-steamroller` | A-Series, Athlon X4 (Steamroller: Kaveri, Godavari) | x86_64, i686 | `-march=bdver3` |
| `amd-excavator` | A-Series, Athlon X4 (Excavator: Carrizo, Bristol Ridge) | x86_64, i686 | `-march=bdver4` |
| `amd-zen` | Ryzen 1000/2000, Threadripper 1000/2000, EPYC 7001 (Zen, Zen+) | x86_64, i686 | `-march=znver1` |
| `amd-zen2` | Ryzen 3000, Threadripper 3000, EPYC 7002 (Zen 2: Matisse, Renoir, Lucienne) | x86_64, i686 | `-march=znver2` |
| `amd-zen3` | Ryzen 5000/6000, Threadripper 5000, EPYC 7003 (Zen 3, Zen 3+) | x86_64, i686 | `-march=znver3` |
| `amd-zen4` | Ryzen 7000/8000, Threadripper 7000, EPYC 9004 (Zen 4) | x86_64, i686 | `-march=znver4` |
| `amd-zen5` | Ryzen 9000, Ryzen AI 300, EPYC 9005 (Zen 5) | x86_64, i686 | `-march=znver5` |
| `amd-geode-lx` | Geode LX | i586 | `-march=geode` |

### How the shipped presets are chosen

- **Flags:** `march` is GCC's name of the processor, one GCC 15 and Clang 21
  both know, because packages built with Clang read the same `CFLAGS`
  (`test_cpu_presets` compiles every preset's flags with the compiler
  alfs-next is built with). Where GCC has no name of its own, a preset uses
  the closest one: the K5 builds for `i586`, Yonah for `prescott` tuned for
  `pentium-m`, Penryn for `core2` plus `-msse4.1`, Alder Lake-N for
  `alderlake`, and Arrow Lake-H for `arrowlake`, without the extensions
  GCC's `arrowlake-s` adds.
- **Without AVX:** Intel's Pentium and Celeron models of the Sandy Bridge to
  Comet Lake generations have no AVX, and the Core i3, Pentium, and Celeron
  models of Westmere no AES-NI; their `-noavx` and `-noaes` presets build for
  the Nehalem instruction set and tune for their generation.
- **32-bit only:** a processor without x86-64 lists only `i586` or `i686`
  (the Pentium 4 Northwood, the Atom N270, the Sempron Paris), so
  `target_arch` cannot be `x86_64` with it.
- **GCC version:** the flags reach only the chroot steps, where the book's
  GCC compiles, so that GCC must know the processor name; with a book whose
  GCC is older than 15, the first package built for a recent processor may
  fail with GCC's "bad value" error.
- **`isa`:** the extensions GCC enables for the preset's flags, named as
  `/proc/cpuinfo` names them, except:
  - 3DNow! (`3dnow`, `3dnowext`) and `3dnowprefetch`: of these GCC
    generates only the `prefetch` and `prefetchw` hints, which also run on
    processors that do not show the flags, and no processor since AMD's
    Bulldozer and Bobcat (2011) has 3DNow!, so listing it would refuse
    every current build host;
  - TSX (`hle`, `rtm`) and SGX, which microcode, firmware, or the kernel
    often turn off, so `/proc/cpuinfo` hides them on processors that have
    them;
  - system instructions and AMX, which compilers never generate on their
    own and programs normally use only after a run-time check (`xsaveopt`,
    `xsavec`, `xsaves`, `fsgsbase`, `clflushopt`, `clwb`, `pku`, `rdpid`,
    `waitpkg`, `movdiri`, `serialize`, `amx_tile`, and the like);
  - extensions the kernel has no `/proc/cpuinfo` name for (AVX-IFMA,
    CMPccXADD, SHA512, and the like).

  `build` therefore never refuses a host for lacking one of these. The
  extensions only intrinsics produce, but code uses without a check once
  the compiler defines their macro (`__AES__`, `__SHA__`, `__RDSEED__`),
  stay in the list: `aes`, `pclmulqdq`, `sha_ni`, `rdrand`, `rdseed`, and
  `adx`.

## Your own presets

`[distro].cpu_preset_paths` lists more preset files and directories; a
directory contributes its `*.toml` files in name order. Relative paths start
at the working directory, like `[books].custom_file`. The menu edits the list
under Settings -> Profile & Books -> CPU preset files and shows your presets
in the Target CPU picker in their vendor and family groups, marked with their
file (`user: my-cpus.toml`), and one with the ID of a shipped preset also with
`replaces shipped`.

A preset of yours with the ID of a shipped one replaces it (with a warning);
an ID defined twice among the shipped files or among yours is an error. When
a file cannot be read, the commands that need the presets stop with the file
and entry named; the menu keeps offering the shipped presets and refuses to
save until the path is fixed.

## File format

A preset file holds `[[cpu]]` entries:

```toml
[[cpu]]
id = "my-pentium4-northwood"
name = "Pentium 4 (Northwood)"
vendor = "Intel"
family = "NetBurst"
year = 2002
archs = ["i686"]
isa = ["fpu", "tsc", "cx8", "cmov", "mmx", "fxsr", "sse", "sse2"]
march = "pentium4"
extra_flags = "-mfpmath=sse"
kernel_cpu = "MPENTIUM4"
```

| Key | Required | Meaning |
|---|---|---|
| `id` | yes | Name stored in `target_cpu`: 1 to 64 lowercase letters, digits, `.`, `_`, and `-`, starting with a letter or digit |
| `name` | yes | Name shown in the menu |
| `vendor`, `family` | no | Manufacturer and microarchitecture, shown in the menu |
| `year` | no | Year of the first release (1970 to 2100) |
| `archs` | yes | Architectures the processor runs (`i586`, `i686`, `x86_64`), the preferred one first |
| `isa` | no | Instruction-set extensions the preset's code may use, named like the `flags` of `/proc/cpuinfo` (`sse2`, `pni` for SSE3, `avx2`); list every one, not only the new ones, but none `/proc/cpuinfo` may hide ([how the shipped presets are chosen](#how-the-shipped-presets-are-chosen)), because `build` refuses a host that lacks one |
| `march` | yes | GCC's `-march` value; packages built with Clang read the same flags, so use a name both compilers know |
| `mtune` | no | GCC's `-mtune` value; left out, GCC tunes for `march` |
| `extra_flags` | no | More C and C++ compiler flags, separated by spaces or tabs |
| `llvm_cpu` | no | LLVM's name of the processor, for Rust's `-C target-cpu`, when it differs from `march` |
| `kernel_cpu` | no | Processor family of the 32-bit x86 kernel, its `CONFIG_` symbol without the prefix (`M586TSC`, `M586MMX`, `M686`, `MPENTIUMII`, `MPENTIUMIII`, `MPENTIUMM`, `MPENTIUM4`, `MK6`, `MK7`, `MCRUSOE`, `MEFFICEON`, `MGEODEGX1`, `MGEODE_LX`, `MCYRIXIII`, `MVIAC3_2`, `MVIAC7`, `MATOM`); only for a processor that runs `i586` or `i686`, and a family the kernel builds for i686 or later needs `i686` in `archs`. Left out, a 32-bit kernel gets `M686` (i686) or `M586TSC` (i586) |

Processor names (`march`, `mtune`, `llvm_cpu`) are lowercase letters, digits,
`.`, `_`, `+`, and `-`. Each word of `extra_flags` starts with `-` and holds
only letters, digits, and `=,._+:/-`, so a preset can never add shell syntax
to a build. Other keys are reported as warnings and ignored. The x86-64
psABI defines the `x86-64-v2` to `x86-64-v4` levels for 64-bit code, so the
presets that use them list only `x86_64`.
