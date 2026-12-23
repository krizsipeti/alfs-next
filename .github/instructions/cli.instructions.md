---
applyTo: "src/cli/**/*,src/main.cpp"
paths:
  - "src/cli/**/*"
  - "src/main.cpp"
---
# CLI (`alfs-builder`) Guidelines

## Essentials (the details follow below)
- One `src/cli/<Name>Command.cpp` per subcommand; `src/main.cpp` only parses and dispatches. No library module (`core`, `parser`, `runner`, `tui`) depends on `src/cli/`.
- A subcommand's options are its `core::CommandSpec`: change them only in the catalog, never as CLI11-only options, so the CLI and the menu form cannot drift apart.
- Events only gain fields (`docs/events.md`): the menu reads a command's events, never its text output.

## Details
- **Structure:** each command file has its options struct, `register_<name>_command()`, and `run_<name>()`; add a new command to `register_commands()` in `src/cli/Commands.cpp`, which fixes the help order. File-local helpers go in an anonymous namespace.
- **Options from the catalog:** a command registers its options with `add_spec_subcommand()` (`src/cli/SpecOptions.hpp`, which also turns `OptionSpec::needs`/`excludes` into CLI11 `needs`/`excludes`) into a `core::OptionValues`. Describe options in `src/core/CommandCatalog.cpp` (the installed-package commands in `src/core/PackageCommandCatalog.cpp`, `custom-add` and `custom-update` in `src/core/CustomCommandCatalog.cpp`, shared builders in `src/core/CatalogOptions.hpp`).
- **Configuration file:** read `--config` through `load_config_option` / `config_file_present` (`src/cli/CommandSupport.hpp`): a missing default `distro.toml` means defaults, a missing file given with `--config` is an error. Options that work without a configuration (`build --build-tree`, `--build-tree-dir`) are applied on both paths. `load_distro_config` prints the "Unknown key" warnings.
- **Books and rules:** load books through `cli::load_base_book` / `cli::load_book` (`CommandSupport`; the parser guidelines apply), and rule files through `core::locate_rules_file` (`plan` and `add` use `core::require_rules_file`, so a plan is never resolved without its rules).
- **Events:** `run_parsed_command()` opens the global `--events` stream and frames the run with `started`/`finished`. `status` and `report` write their result once as `build_status`/`build_report` after the unchanged text output; `installed`, `files`, `owner`, `add`, `remove`, `prefetch`, `image`, `pack`, `custom-add`, and `custom-update` end with a `summary` event (`add`/`remove`/`custom-add --dry-run` write the summary the real run would, titled as a preview). A new field goes into the writer, the tolerant reader, and `docs/events.md`; never rename or remove one.
- **Stopping and safety:** `build`, `add`, `prefetch`, `custom-add`, and `custom-update` install `install_build_signal_handlers()`. Commands that build what they load (`plan`, `add`) load the custom packages with `CustomLocks::Required`; the menu and `installed` use `CustomLocks::Optional`, which lists a tracked package without a locked release and warns. `build` refuses a plan with LFS/MLFS nodes while the root password hash is empty (`core::missing_root_password`) before the host-tool check and the rootfs lock; a dry run only warns. `build`/`add`/`remove` hold the rootfs lock exclusively, `deploy`/`image`/`pack` shared.
- **Tests:** CLI-level tests set `ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"` and assert the exit code plus the command's own summary output or events.
