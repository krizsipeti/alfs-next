---
name: add-config-option
description: Add a new configuration option end-to-end across DistroConfig, distro.example.toml, the FTXUI ConfigMenu TUI, and unit tests.
---
# Adding a New Configuration Option (End-to-End)

Use this workflow when introducing a new setting to any section of `distro.toml` (`[distro]`, `[books]`, `[dependencies]`, `[build]`, `[system]`, `[selection]`, `[image]`, or `[mirrors]`). Follow `.github/instructions/tui-config.instructions.md` for the section-specific rules.

## Steps

1. **Update the Data Model (`include/alfs/core/Config.hpp`, `src/core/Config.cpp`):**
   - Add the new field to `core::DistroConfig` with a sensible default value and an English Doxygen (`///`) comment.
   - Read the key in `DistroConfig::load_from_file` using `read_value(...)` and serialize it in `DistroConfig::save_to_file`.

2. **Update the Configuration Template (`distro.example.toml`):**
   - Add the new key with its default value and an explanatory comment under the matching TOML section.
   - Never modify or commit the local git-ignored `distro.toml`.

3. **Integrate into the FTXUI TUI (`ConfigMenu::Session`, `src/tui/ConfigMenu*.cpp`):**
   - Skip this step for `[mirrors]` (hand-edited only, never a TUI field) and `[selection]` (edited through the package browser).
   - Add a `Session` member for the edited value (or bind directly to `config_.<field>` for boolean toggles) and one for the component in `src/tui/ConfigMenuDetail.hpp`, and create the component (`Input`, `Checkbox`, or a selector row from `make_choice_selector`, styled with `mc_input_option()`, `mc_checkbox_option()`, or `mc_selector_option()`) in the matching `build_*_controls` phase of `src/tui/ConfigMenuSettings.cpp`.
   - Add the component to the container and the renderer of the matching page (`make_distribution_page`, `make_dependencies_page`, `make_build_settings_page`, `make_build_layout_page`, `make_optimization_page`, `make_system_page`, `make_kernel_page`, or `make_image_page`) and render it using `render_input_row` where applicable.
   - If the control is a text `Input`, register it in `text_inputs_` (`build_layout` in `src/tui/ConfigMenu.cpp`) so global shortcuts (`1`–`7`, `/`) do not intercept typing.
   - Validate the value in `validate_build_settings` or `validate_selection_settings` and copy it in `apply_settings` (`src/tui/ConfigMenuSave.cpp`).

4. **Wire into `BuildPlan` / `Executor` / CLI (`include/alfs/core/BuildPlan.hpp`, `include/alfs/core/SystemConfig.hpp`, `include/alfs/core/PackageNode.hpp`, `src/core/PackageNode.cpp`, the subcommand files in `src/cli/` (e.g. `BuildCommand.cpp`, `AddCommand.cpp`), `src/runner/Executor.cpp`):**
   - If the option affects plan generation or execution, propagate it from `DistroConfig` to `BuildPlan` or `BuildOptions` (and update `PackageNode::compute_node_hash()` if it changes build outputs).

5. **Add Unit Tests (`tests/test_config.cpp`):**
   - Test parsing the new option, verifying its default value when omitted, and round-tripping via `save_to_file` / `load_from_file`.
   - Build and run CTest:
     ```bash
     cmake --build build --parallel && ctest --test-dir build --output-on-failure
     ```
     Run the configure step from `.github/copilot-instructions.md` first if `build/` is not configured or CMake files changed.
