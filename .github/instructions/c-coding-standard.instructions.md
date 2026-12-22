---
applyTo: "src/**/*.c,cmake/**/*.c,cmake/**/*.h"
paths:
  - "src/**/*.c"
  - "cmake/**/*.c"
  - "cmake/**/*.h"
---
# C17 Coding Standard for Preloaded Shims (`alfs-next`)

C code in this project is limited to small `LD_PRELOAD` libraries that run inside every sandboxed build process: `src/runner/chown_shim.c` → `libalfs_chown_shim.so` (also built 32-bit into `lib32/` when the C compiler links 32-bit programs) and `src/runner/uname_shim.c` → `lib32/libalfs_uname_shim.so` (32-bit only: the machine name of an i586 plan's chroot steps). They must be tiny, dependency-free, and invisible to the program they are loaded into. The other C files are not shims, so only the **Standard** and **Warnings** points of section 1 and sections 2 and 5 bind them (the interposer contract and the shim's memory and I/O limits do not apply): `cmake/bubblewrap/cap_from_name.c` (the `cap_from_name()` replacement the bundled Bubblewrap links instead of libcap) runs inside the host-built `bwrap`, and its `_GNU_SOURCE` comes from the `alfs_bwrap` target; `src/runner/ia32_probe.c` → `alfs-ia32-probe` is a freestanding static 32-bit program without libc (its entry point makes the `exit` system call) that tells whether the kernel runs 32-bit programs. CI holds every C file to the same clang-format 21, clang-tidy (`cmake/.clang-tidy` keeps the C naming rules), and `-Wall -Wextra -Wpedantic` checks (with `-Werror` under `ALFS_WARNINGS_AS_ERRORS`). Everything else is C++20 (see `cpp-coding-standard.instructions.md`). The rules follow the SEI CERT C Coding Standard and the GCC hardening guidance.

## 1. Language, Compiler, and Build
- **Standard:** ISO C17 (`C_STANDARD 17`, `C_STANDARD_REQUIRED ON`, no GNU dialect). C23 features (`nullptr`, `[[nodiscard]]`, `constexpr`, `bool` keyword) may be adopted only once the minimum supported GCC is 14 or newer.
- **Warnings:** Must compile without warnings under `-Wall -Wextra -Wpedantic`. Prefer also keeping new code clean under `-Wconversion -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes`.
- **Feature macros:** Define `_GNU_SOURCE` (needed for `RTLD_NEXT`) once, as the first line of code, before any `#include`.
- **Built with the project:** Shims are compiled by CMake next to `alfs-builder` and located at run time (`ownership_recorder_path()`, `machine_name_shim_path()`). Never compile C at run time.
- **Freestanding mindset:** Link only against libc and `libdl`. No C++ runtime, no third-party libraries, no global constructors/destructors (`__attribute__((constructor))`) doing real work.

## 2. Naming and Formatting
- Same layout as the C++ code (`.clang-format`): Allman braces, 4-space indentation, no tabs, lines up to 100 columns.
- Functions, variables, and parameters: `snake_case`. Macros and enum constants: `UPPER_SNAKE_CASE`. Function-pointer typedefs: `snake_case_function` (e.g., `chown_function`).
- One shim per file; the file and the resulting library share the name (`chown_shim.c` → `libalfs_chown_shim.so`).
- Include order: `_GNU_SOURCE`, then system headers in alphabetical order (`<dlfcn.h>`, `<errno.h>`, ...).
- Always use braces around the body of `if`, `else`, `for`, and `while`, even for single statements, in new or modified code.

## 3. Interposer Contract (Never Violate)
- **Exported symbols:** Only the interposed libc entry points (`chown`, `fchown`, `lchown`, `fchownat`, ...) have external linkage. Every helper is `static`. Build shims with `-fvisibility=hidden` and mark the interposed functions `__attribute__((visibility("default")))` when that flag is enabled.
- **Preserve libc semantics:** Call the real function via `dlsym(RTLD_NEXT, "<name>")` first, then record. Return exactly what libc returned unless the documented rootless emulation applies (`EPERM`/`EINVAL` from unmapped IDs → success).
- **Preserve `errno`:** Save `errno` on entry and immediately after the real call. On success (including emulated success) restore the entry value; on failure return the libc error. Helper failures must never leak a changed `errno` to the caller.
- **Never abort the host program:** No `abort()`, `exit()`, or `assert()`. Report recording failures with a single best-effort `write(STDERR_FILENO, ...)` and continue.
- **Thread and fork safety:** The preloaded process may be multithreaded. Use no mutable global state except lazily cached `dlsym` results in C11 `<stdatomic.h>` variables (acquire/release); serialize writes to shared files with `flock`.
- **Target glibc compatibility:** Shims run inside programs linked against the *target* glibc, so they must not need newer symbol versions than necessary (today at most `GLIBC_2.34`, from `dlsym`; check with `objdump -T`). Do not use pthread, and avoid `strtol`/`strtoul`, which glibc 2.38+ redirects to `__isoc23_*` under `_GNU_SOURCE`; parse digits by hand.
- **Argument contracts:** Follow glibc's declarations: path arguments are `nonnull`, so do not test them for `NULL` (GCC removes such checks and warns with `-Wnonnull-compare`).
- **Resolve symbols safely:** Convert `void *` from `dlsym` to function pointers through a `union` (ISO C forbids the direct cast) and fail with `errno = ENOSYS` when the symbol is missing.

## 4. Memory, Strings, and I/O
- **No dynamic allocation in interposed paths:** no `malloc`, and no stdio streams (`fopen`/`fdopen` allocate); read files with `pread`/`read` into fixed buffers. Keep stack use small (a few `PATH_MAX` buffers, no `PATH_MAX`-sized index arrays): threads may have small stacks. Never use VLAs or `alloca`.
- **Bounded string handling only:** `snprintf` with truncation checks, `memcpy` with explicit lengths. Never use `strcpy`, `strcat`, `sprintf`, `gets`, or `strtok` (use `strtok_r`).
- **Numbers:** Parse digits by hand (see section 3: no `strtoul`/`strtol`), check the terminator, and bound the value by the target type (an ID must fit `uid_t`/`gid_t` and must not be `(uid_t)-1`); never use `atoi`.
- **File descriptors:** Open with `O_CLOEXEC`; close every descriptor on every path (single cleanup label `goto cleanup;` is allowed for multi-resource functions). Retry `write`, `pread`, and `flock` on `EINTR` and handle short writes.
- **Path resolution:** Record the path the kernel changed. A followed path is resolved with `realpath()`; a no-follow path (`lchown`, `AT_SYMLINK_NOFOLLOW`) resolves only its directory part and appends the last component. Never collapse `..` lexically before resolving: after a symbolic link, `..` is the parent of the link's target. Lexical cleanup is only the fallback when `realpath()` fails. Descriptor paths ending in ` (deleted)` are not recorded. Resolve nothing when no map is configured, nothing changes, or the call failed for a reason that is not emulated.
- **Path handling:** Treat paths as untrusted: reject embedded tab/newline characters before writing to tab-separated logs, and check every `snprintf`/`readlink` result for truncation.
- **Integer conversions:** Cast explicitly between signed and unsigned types (`(size_t)length`) only after checking for negative values.

## 5. Documentation
- Use the same English Doxygen (`///`) blocks as the C++ code: `@brief`, `@param`, `@return`. C has no exceptions: omit `@throws` and document failure through `@return` and `errno` instead.
- Start each file with a block comment describing what is interposed, why, and which environment variables it reads (e.g., `ALFS_OWNERSHIP_LOG`).

## 6. Testing
- `tests/test_ia32_builds.cpp` preloads the 32-bit builds into a 32-bit program (the machine name shim's accepted names, the recorder), on the host and in an i586 plan's chroot.
- `tests/test_chown_shim.cpp` calls the built library through `dlopen` (exact `errno`, emulated `EPERM`, partial updates, `AT_EMPTY_PATH`, `..` after a symbolic link for `fchownat` and `lchown`, `AT_SYMLINK_NOFOLLOW` recording the link, out-of-range IDs and overlong lines ignored when merging, no recording without a log, hidden helpers) and through real `LD_PRELOAD` of coreutils `chown` (symlink following and `-h`). Extend it for every behavior change.
