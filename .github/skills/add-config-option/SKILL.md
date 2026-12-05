---
name: add-config-option
description: Add a new configuration option end-to-end across DistroConfig, distro.example.toml, the FTXUI ConfigMenu TUI, and unit tests.
---
# Adding a New Configuration Option (End-to-End)

Use this workflow when introducing a new setting to any section of `distro.toml` (`[distro]`, `[books]`, `[dependencies]`, `[build]`, or `[system]`).

## Steps

1. **Update the Data Model (`include/alfs/core/Config.hpp`, `src/core/Config.cpp`):**
   - Add the new field to `core::DistroConfig` with a sensible default value and an English Doxygen (`///`) comment.
   - Read the key in `DistroConfig::load_from_file` using `read_value(...)` and serialize it in `DistroConfig::save_to_file`.

2. **Update the Configuration Template (`distro.example.toml`):**
   - Add the new key with its default value and an explanatory comment under the matching TOML section.
   - Never modify or commit the local git-ignored `distro.toml`.

3. **Integrate into the FTXUI TUI (`src/tui/ConfigMenu.cpp`):**
   - Create a local state variable (or bind directly to `config.<field>` for boolean toggles) and an FTXUI component (`Input`, `Checkbox`, or `Radiobox` styled with `mc_input_option()`, `mc_checkbox_option()`, or `mc_radiobox_option()`).
   - Add the component to the appropriate submenu container (`distribution_page_content`, `system_page_content`, `kernel_page_content`, `build_page_content`, or `dependencies_page_content`) and render it using `render_input_row` where applicable.
   - If the control is a text `Input`, register it in the `text_inputs` array so global shortcuts (`1`–`5`, `/`) do not intercept typing.
   - Validate and persist the value inside `save_configuration`.

4. **Wire into `BuildPlan` / `Executor` / CLI (`src/core/PackageNode.hpp`, `src/main.cpp`, `src/runner/Executor.cpp`):**
   - If the option affects plan generation or execution, propagate it from `DistroConfig` to `BuildPlan` or `BuildOptions` (and update `PackageNode::compute_node_hash()` if it changes build outputs).

5. **Add Unit Tests (`tests/test_config.cpp`):**
   - Test parsing the new option, verifying its default value when omitted, and round-tripping via `save_to_file` / `load_from_file`.
   - Build and run CTest:
     ```bash
     cmake --build build --parallel && ctest --test-dir build --output-on-failure
     ```
