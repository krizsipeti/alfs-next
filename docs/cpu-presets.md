# CPU presets

A CPU preset describes a processor a system can be built for: the target
architectures it runs and the compiler settings that suit it. Select one with
`[distro].target_cpu` in `distro.toml`, or in the menu under Settings ->
Profile & Books -> Target CPU. Without a target CPU, the system is built for
the generic processor of `target_arch`, as before.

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
- **Plan and resume:** `target_cpu` is part of the plan's configuration hash,
  so a saved plan becomes stale when it changes. The flags are part of the
  node hashes, so `build --resume` rebuilds the affected packages.

Until cross-building is supported, `build` and `add` refuse a target CPU this
host cannot build for: `target_arch` must be the host's architecture
(`uname -m`), and the host processor must have every extension in the
preset's `isa` list, because configure checks and test suites run the code a
build compiles. A dry run and `add --register` skip that check, and `plan`
only warns, because its plan may be built on another host. `plan` and
`status` refuse a preset that does not exist, does not run `target_arch`, or
is combined with `native`.

## Shipped presets

`rules/cpu_presets/*.toml` (installed with the other rules) holds the
presets alfs-next ships:

| ID | Processor | Architectures | GCC flags |
|---|---|---|---|
| `x86-64-v1` | x86-64 baseline | x86_64 | `-march=x86-64` |
| `x86-64-v2` | SSE4.2, POPCNT | x86_64 | `-march=x86-64-v2` |
| `x86-64-v3` | AVX2, FMA, BMI2 | x86_64 | `-march=x86-64-v3` |
| `x86-64-v4` | AVX-512 | x86_64 | `-march=x86-64-v4` |
| `generic-i686-sse2` | Pentium 4 class | i686 | `-march=pentium4 -mtune=generic` |
| `generic-i686` | Pentium Pro class | i686 | `-march=i686 -mtune=generic` |
| `generic-i586` | Pentium class | i586 | `-march=i586` |

## Your own presets

`[distro].cpu_preset_paths` lists more preset files and directories; a
directory contributes its `*.toml` files in name order. Relative paths start
at the working directory, like `[books].custom_file`. The menu edits the list
under Settings -> Profile & Books -> CPU preset files and shows your presets
in the Target CPU list, marked `user`.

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
```

| Key | Required | Meaning |
|---|---|---|
| `id` | yes | Name stored in `target_cpu`: 1 to 64 lowercase letters, digits, `.`, `_`, and `-`, starting with a letter or digit |
| `name` | yes | Name shown in the menu |
| `vendor`, `family` | no | Manufacturer and microarchitecture, shown in the menu |
| `year` | no | Year of the first release (1970 to 2100) |
| `archs` | yes | Architectures the processor runs (`i586`, `i686`, `x86_64`), the preferred one first |
| `isa` | no | Instruction-set extensions the preset's code may use, named like the `flags` of `/proc/cpuinfo` (`sse2`, `pni` for SSE3, `avx2`); list every one, not only the new ones |
| `march` | yes | GCC's `-march` value |
| `mtune` | no | GCC's `-mtune` value; left out, GCC tunes for `march` |
| `extra_flags` | no | More C and C++ compiler flags, separated by spaces or tabs |
| `llvm_cpu` | no | LLVM's name of the processor, for Clang and Rust's `-C target-cpu`, when it differs from `march` |

Processor names (`march`, `mtune`, `llvm_cpu`) are lowercase letters, digits,
`.`, `_`, `+`, and `-`. Each word of `extra_flags` starts with `-` and holds
only letters, digits, and `=,._+:/-`, so a preset can never add shell syntax
to a build. Other keys are reported as warnings and ignored. GCC refuses the
`x86-64-v2` to `x86-64-v4` levels in 32-bit mode, so presets that use them
list only `x86_64`.
