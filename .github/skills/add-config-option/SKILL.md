---
name: add-config-option
description: Add a new configuration option end-to-end across DistroConfig, distro.example.toml, the FTXUI ConfigMenu TUI, and unit tests.
---
# Adding a New Configuration Option (End-to-End)

Use this workflow when introducing a new setting to any section of `distro.toml` (`[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`, `[selection]`, `[image]`, `[mirrors]`, `[firmware]`, or `[replaceables]`). Follow `.github/instructions/tui-config.instructions.md` for the section-specific rules.

## Steps

1. **Update the Data Model (`include/alfs/core/Config.hpp`, `src/core/Config.cpp`, `src/core/ConfigSave.cpp`):**
   - Add the new field to `core::DistroConfig` with a sensible default value and an English Doxygen (`///`) comment.
   - Read the key in `DistroConfig::load_from_file` using `read_value(...)` and serialize it in `DistroConfig::to_toml` (`ConfigSave.cpp`).

2. **Update the Configuration Template (`distro.example.toml`):**
   - Add the new key with its default value and an explanatory comment under the matching TOML section.
   - Never modify or commit the local git-ignored `distro.toml`.

3. **Integrate into the FTXUI TUI (`ConfigMenu::Session`, `src/tui/ConfigMenu*.cpp`):**
   - Skip this step for `[mirrors]` (hand-edited only, never a TUI field), `[selection]` (edited through the package browser), and `[replaceables]` (edited on the Book Placeholders page, whose rows come from the selected packages' placeholders).
   - Add a `Session` member for the edited value (or bind directly to `config_.<field>` for boolean toggles) and one for the component in `src/tui/ConfigMenuDetail.hpp`, and create the component in the matching `build_*_controls` phase of `src/tui/ConfigMenuSettings.cpp`: a `Checkbox` (`mc_checkbox_option()`), a selector row from `make_choice_selector` for a fixed list, or a value row from `make_value_setting` for any other value. Never add an inline text `Input`.
   - For a value row, fill an `alfs::tui::ValueSetting` (`include/alfs/tui/ValueSetting.hpp`): `label`, dialog `title`, `value`, presets in `choices` (with `allow_custom = false` for a closed list), a `hint`, and a `validate` such as `number_validator` or `characters_validator`. Give an optional setting an `empty_text` (`none`, `kernel default`, …) so its unset state is shown dimmed and distinct from user values.
   - Add the component to the matching page in `src/tui/ConfigMenuPages.cpp` (`make_profile_page`, `make_dependencies_page`, `make_identity_page`, `make_console_page`, `make_network_page`, `make_kernel_page`, `make_build_page`, `make_sources_page`, `make_outputs_page`, `make_image_page`, or `make_placeholders_page`): list it among the page's focusable rows passed to `make_settings_page` and render it in the same order (wrap rows that are hidden for some choices in `Maybe`).
   - Validate the value in `validate_build_settings`, `validate_selection_settings`, or `validate_system_settings` and copy it in `apply_settings` or `apply_system_settings` (`src/tui/ConfigMenuSave.cpp`).

4. **Wire into `BuildPlan` / `Executor` / CLI (`include/alfs/core/BuildPlan.hpp`, `include/alfs/core/SystemConfig.hpp`, `include/alfs/core/PackageNode.hpp`, `src/core/PackageNode.cpp`, the subcommand files in `src/cli/` (e.g. `BuildCommand.cpp`, `AddCommand.cpp`), `src/runner/Executor.cpp`):**
   - If the option affects plan generation or execution, propagate it from `DistroConfig` to `BuildPlan` or `BuildOptions` (and update `PackageNode::compute_node_hash()` if it changes build outputs).

5. **Add Unit Tests (`tests/test_config.cpp`):**
   - Test parsing the new option, verifying its default value when omitted, and round-tripping via `save_to_file` / `load_from_file`.
   - Cover new presets or validators of a value row in `tests/test_value_setting.cpp`.
   - Build and run CTest:
     ```bash
     cmake --build build --parallel "$(nproc)" && ctest --test-dir build --output-on-failure
     ```
     Run the configure step from `.github/copilot-instructions.md` first if `build/` is not configured or CMake files changed.
