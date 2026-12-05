---
applyTo: "include/alfs/**,src/**,tests/**"
---
# C++20 Coding Standard & Documentation Rules (`alfs-next`)

Strictly adhere to the following formatting, naming, language, and documentation standards in all new or modified C++ header (`.hpp`) and source (`.cpp`) files.

## 1. Naming Conventions
- **Namespaces:** Lowercase matching the directory structure (`alfs::core`, `alfs::parser`, `alfs::runner`, `alfs::tui`).
- **Types (`class`, `struct`, `enum class`):** `PascalCase` (e.g., `DistroConfig`, `PackageNode`, `NamespaceJail`, `ExecContext`).
- **Functions & Methods:** `snake_case` (e.g., `execute_plan`, `run_in_context`, `save_configuration`).
- **Local Variables & Parameters:** `snake_case` (e.g., `rootfs_dir`, `selected_index`, `env_preamble`).
- **Member Variables:**
  - Private/protected class data members: `snake_case_` with a trailing underscore (e.g., `opts_`, `jail_`, `rootfs_dir_`).
  - Public data struct fields: `snake_case` without trailing underscore (e.g., `BuildOptions::run_tests`, `PackageNode::node_id`).
- **Constants & `constexpr` Values:** `kPascalCase` prefix (e.g., `kMcBlue`, `kMcCyan`, `kDefaultTimeout`).
- **File Names:**
  - Files defining a class: `PascalCase.hpp` / `PascalCase.cpp` (e.g., `Executor.hpp`, `ConfigMenu.cpp`).
  - Test and helper files: `snake_case.cpp` / `snake_case.hpp` (e.g., `test_sandbox.cpp`, `test_chroot_environment.hpp`).

## 2. Formatting & File Structure
- **Header Guard:** Every `.hpp` file must begin with `#pragma once`.
- **Include Order:**
  1. Corresponding own header in `.cpp` files (e.g., `#include "alfs/runner/NamespaceJail.hpp"`).
  2. Internal project headers (`#include "alfs/..."`).
  3. Third-party library headers (`#include <ftxui/...>`, `#include <nlohmann/json.hpp>`, etc.).
  4. C++ standard library headers (`#include <filesystem>`, `#include <string>`, etc.).
  5. POSIX / system headers (`#include <unistd.h>`, `#include <sys/wait.h>`).
- **Braces (Allman Style):** Place opening `{` on a new line for functions, classes, structs, loops, and conditional blocks.
- **Indentation:** 4 spaces (tabs are forbidden).
- **Internal Helpers:** Place file-local helper functions and constants inside an anonymous namespace (`namespace { ... }`) in `.cpp` files rather than using `static`.

## 3. Modern C++20 & GCC Guidelines
- **Memory Management:** Strict RAII. Raw `new` and `delete` are forbidden; use value semantics, `std::unique_ptr`, or standard containers.
- **Filesystem & Strings:** Use `std::filesystem::path` for filesystem paths, `std::string_view` for read-only string parameters, and `std::from_chars` for numeric parsing.
- **Const Correctness:** Mark all member functions that do not mutate object state as `const`, and mark single-argument constructors as `explicit`.
- **Error Handling:** Throw descriptive `std::runtime_error` exceptions for runtime/system failures, or use `std::error_code` where failure is an expected control-flow branch (e.g., checking file existence).
- **GCC (`g++` / `libstdc++`) Compatibility:**
  - Avoid non-standard GNU extensions (such as statement expressions `({ ... })` or variable-length arrays) so the codebase compiles cleanly with `-std=c++20 -Wpedantic`.
  - Always explicitly include every standard header used in `.hpp` files (e.g., `<cstdint>`, `<string>`, `<vector>`, `<filesystem>`); never rely on transitive `libstdc++` includes.
  - Use the C++17/20 `[[maybe_unused]]` attribute for intentionally unused parameters required by an interface instead of `(void)param;`.
  - Mark functions whose return values must not be ignored (such as hash computations, process exit codes, or validation helpers) with `[[nodiscard]]`.

## 4. Mandatory English Doxygen Documentation
**Every new or modified function, method, class, and non-trivial struct must have English Doxygen (`///`) comments!**

### Placement Rules:
- **Public and Protected API (`.hpp` files):** Provide a complete Doxygen block above every class, struct, enum, and method declaration.
- **Private Methods and File-Local Helpers (`.cpp` files):** Provide a concise `/// @brief ...` summary along with `@param`, `@return`, and `@throws` tags above the definition.
- **No Boilerplate Comments:** Describe the function's **purpose, contract (pre/post-conditions), and side effects** (such as filesystem mutations or exceptions) rather than restating the function name.

### Standard Doxygen Template:
```cpp
/// @brief Concise summary of the function's purpose and side effects.
///
/// @param param_name Role, expected format, or valid range of the parameter.
/// @return Meaning of the return value (e.g., exit status, success flag).
/// @throws std::runtime_error Conditions under which an exception is thrown.
```
