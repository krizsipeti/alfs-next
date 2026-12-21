---
applyTo: "include/alfs/**/*,src/**/*.cpp,src/**/*.hpp,tests/**/*"
paths:
  - "include/alfs/**/*"
  - "src/**/*.cpp"
  - "src/**/*.hpp"
  - "tests/**/*"
---
# C++20 Coding Standard & Documentation Rules (`alfs-next`)

## Essentials (the details follow below)
- `clang-format` 21 and `.github/scripts/clang-tidy.sh build` must be clean; a `NOLINT` names its check and says why.
- Every new or modified function, method, class, and non-trivial struct has English Doxygen (`/// @brief`, `@param`, `@return`, `@throws`).
- Naming: types `PascalCase`, functions and variables `snake_case`, private members `snake_case_`, constants `kPascalCase`; `#pragma once`; file-local helpers in an anonymous namespace.
- Strict RAII, no raw `new`/`delete`; child processes through `core::run_subprocess`; state files through `core::write_file_atomically`.
- Functions aim at ~60 lines (100 is a refactoring task), `.cpp` files stay under ~1,000 lines.

Strictly adhere to the following formatting, naming, language, and documentation standards in all new or modified C++ header (`.hpp`) and source (`.cpp`) files. C sources (`src/**/*.c`) follow `c-coding-standard.instructions.md` instead.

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
  - Files defining a class: `PascalCase.hpp` / `PascalCase.cpp` named after the main type or module (e.g., `Executor.hpp`, `ConfigMenu.cpp`; `Config.hpp` holds `DistroConfig`; enums used across modules, such as `ExecContext` and `BookSource`, have their own header, while an enum that only describes one type's field, such as `CommandRole` in `BuildStep.hpp`, stays with that type).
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
- **Indentation:** 4 spaces (tabs are forbidden). Namespace contents are **not** indented (`NamespaceIndentation: None`), and every namespace closes with `} // namespace <name>`.
- **Formatter and Linter:** The repository's `.clang-format` (Allman, 4 spaces, 100 columns, regrouped includes, `const` before the type) and `.clang-tidy` (bugprone, CERT, Core Guidelines, modernize, performance, readability, naming, and function-size checks) are the source of truth for layout and naming; run `clang-format -i` on changed files and keep `.github/scripts/clang-tidy.sh build` clean (CI enforces every `.clang-tidy` check but `readability-function-size`). A `NOLINT` names its check and says why (`// NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child has one thread.`).
- **Internal Helpers:** Place file-local helper functions and constants inside an anonymous namespace (`namespace { ... }`) in `.cpp` files rather than using `static` (this includes the `src/cli/` command files).

## 2a. File Organization & Function Size
Based on the C++ Core Guidelines (SF.*, F.2, F.3, C.1) and LLVM/Google practice:
- **One primary type per header:** Each header declares one class with behavior (or one cohesive group of free functions) and is named after it (`Executor.hpp` → `Executor`). Small value types that exist only as that type's API (its options struct, result struct, or a private enum) may live in the same header; any type that other modules use on its own (e.g., `BuildPlan`, `SystemConfig`, `SourceArtifact`) gets its own header named after it.
- **Matching source file:** `Foo.cpp` implements `Foo.hpp` and includes it first. A very large implementation may be split by responsibility into `Foo<Topic>.cpp` files (e.g., `ExecutorArtifacts.cpp`) that implement the same header; helpers they share are declared in an internal, non-installed `src/<module>/FooDetail.hpp` (namespace `detail`, e.g. `src/runner/ExecutorDetail.hpp`), while helpers used by one file stay in its anonymous namespace. Never put two unrelated classes in one `.cpp`.
- **Self-contained headers:** Every header compiles on its own (SF.11), never contains `using namespace` (SF.7), and includes what it uses.
- **Function size:** A function does one thing (F.2) and fits on one screen: aim for at most ~60 lines and treat anything over 100 lines as a refactoring task (F.3). Long lambdas count as functions; move them into named helpers in the anonymous namespace.
- **File size:** Keep `.cpp` files under ~1,000 lines; split by responsibility before that (e.g. `BookLoader*.cpp` with `src/parser/BookLoaderDetail.hpp`, `DependencyResolver*.cpp`, `ImageBuilder*.cpp`, `DiskImage*.cpp`, `Config*.cpp`). A split moves code unchanged; shared helpers go into the `detail` namespace of the `FooDetail.hpp`, whose default arguments appear only in that declaration. A `FooDetail.hpp` never contains `using namespace`; its `.cpp` files may say `using namespace detail;` after their includes.
- **Configuration file:** Commands read `--config` through `load_config_option` / `config_file_present` (`src/cli/CommandSupport.hpp`): a missing default `distro.toml` means defaults, a missing file given with `--config` is an error. Options that work without a configuration (`build --build-tree`, `--build-tree-dir`) must be applied on both paths. System settings come from the plan, overridden by `distro.toml` only where the file sets them (`*_configured`).
- **Subcommands and phases:** Each CLI subcommand has its own `src/cli/<Name>Command.cpp` with an options struct, `register_<name>_command()`, and `run_<name>()` (add new ones to `register_commands()` in `Commands.cpp`, which fixes the help order); `src/main.cpp` only parses and dispatches; long workflows are a sequence of named phase functions operating on one explicit context: a private nested class declared in the header and defined only in the `.cpp` (`Executor::PlanRun`, `DependencyResolver::Resolution`, `ConfigMenu::Session`).

## 3. Modern C++20 & GCC Guidelines
- **Memory Management:** Strict RAII. Raw `new` and `delete` are forbidden; use value semantics, `std::unique_ptr`, or standard containers.
- **Filesystem & Strings:** Use `std::filesystem::path` for filesystem paths, `std::string_view` for read-only string parameters, and `std::from_chars` for numeric parsing.
- **Const Correctness:** Mark all member functions that do not mutate object state as `const`, and mark single-argument constructors as `explicit`.
- **State and Target Files:** Write state files (checkpoints, `installed.json`, manifests, generated configuration, `distro.toml`, `alfs-versions.lock`, the menu's run history and saved defaults) with `core::write_file_atomically` or `core::create_file_exclusively` (`alfs/core/SafeFile.hpp`), never `std::ofstream` plus `rename` or a writer of their own: they use a random temporary name created with `O_EXCL | O_NOFOLLOW`, `fsync` the file and its directory, and replace (not follow) a link at the destination. The one exception is the build plan (`build-plan/`): many files that `plan` can always write again, so `write_json_file` writes them in place (no `fsync` per node) and checks the stream after `close()`. A file inside a target root filesystem passes that root, so every component resolves inside it (`openat2` with `RESOLVE_IN_ROOT`): build commands can plant links there, and an absolute one must never lead a host-side write, read (`core::read_regular_file`) or removal (`core::open_directory_in_root` plus `*at` calls) onto the host.
- **Child Processes:** Run a program and wait for it with `core::run_subprocess` (`alfs/core/Subprocess.hpp`): it uses `posix_spawn`, so nothing runs in a forked copy of the multithreaded process; it closes every inherited descriptor above stderr, resets every signal to its default and unblocks them (a parent that ignores `SIGPIPE` under `--events` does not pass that on), retries `EINTR`, caps captured output, kills on a timeout, and always reaps. Do not add new `fork()`/`exec` wrappers. Only code that needs more than that keeps its own `fork()` (the sandbox subreaper in `NamespaceJail`, `JobRunner`'s streaming child, `DetachedProcess`'s double fork, `ImageBuilder`'s input pipe); it builds `argv`/`envp` before `fork()`, makes only async-signal-safe calls in the child, opens descriptors with `O_CLOEXEC`, closes (`core::close_descriptors_from`) or marks close-on-exec (`core::close_descriptors_on_exec_from`, `alfs/core/ChildDescriptors.hpp`) every descriptor above stderr before `exec` (bwrap passes open descriptors on into the sandbox, and another thread may have opened one without `O_CLOEXEC`), saves `errno` right after a failing call, closes every descriptor on every error path, and resets signals. A process (group) is signaled only while it is known to be unreaped: `JobRunner` reaps and signals under one mutex (`reaped_`), because a reaped PID may already belong to another process.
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
