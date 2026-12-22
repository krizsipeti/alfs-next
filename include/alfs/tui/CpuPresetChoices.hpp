#pragma once

#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/tui/ValueSetting.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief The CPU presets the menu offers, and why some of them could not be read.
struct MenuCpuPresets
{
    /// @brief The shipped presets and, when every user path could be read, the user's.
    core::CpuPresetCatalog catalog;
    /// @brief Why the user's preset files were left out; empty when they were all read.
    std::string error;
};

/// @brief Loads the CPU presets for the menu without throwing.
///
/// @details A missing user path or a rejected preset file leaves out every user
/// preset and keeps the reason in `error`, so the menu stays usable while the
/// path is corrected.
///
/// @param paths `[distro].cpu_preset_paths`.
/// @return The presets and the reason user presets are missing, if any.
/// @throws None.
[[nodiscard]] MenuCpuPresets load_menu_cpu_presets(const std::vector<std::string> &paths);

/// @brief Builds the choices of the Target CPU row: one per preset, in catalog order.
///
/// @param catalog Presets to offer.
/// @return The ID with the name, vendor, family, year, and architectures; user presets are
///         marked `user`.
/// @throws None.
[[nodiscard]] std::vector<ValueChoice> cpu_preset_choices(const core::CpuPresetCatalog &catalog);

/// @brief Builds the choices of the Target architecture row.
///
/// @param cpu Selected target CPU, or nullptr for the generic processor.
/// @return `x86_64` and `i686` without a CPU, otherwise the architectures the CPU runs, its
///         preferred one first.
/// @throws None.
[[nodiscard]] std::vector<ValueChoice> target_arch_choices(const core::CpuPreset *cpu);

/// @brief Describes the selected target CPU next to its row.
///
/// @param catalog Presets the menu offers.
/// @param target_cpu Edited `[distro].target_cpu`.
/// @param target_arch Edited `[distro].target_arch`.
/// @return The preset's name; a `⚠` warning when the ID is unknown or the processor does not
///         run @p target_arch; empty without a target CPU.
/// @throws None.
[[nodiscard]] std::string target_cpu_status(const core::CpuPresetCatalog &catalog,
                                            std::string_view target_cpu,
                                            std::string_view target_arch);

/// @brief Explains on the Build page what the target CPU does with an optimization preset.
///
/// @param cpu Selected target CPU, or nullptr.
/// @param preset Selected optimization preset (`none`, `safe`, `aggressive`, `native`,
///        `custom`).
/// @return One sentence (starting with `⚠` for `native`), or empty without a CPU.
/// @throws None.
[[nodiscard]] std::string cpu_optimization_note(const core::CpuPreset *cpu,
                                                std::string_view preset);

/// @brief Resolves the flags the menu shows for a configuration without throwing for
///        target CPU problems.
///
/// @details A target CPU missing from @p catalog, and `native` combined with a
/// target CPU, give the flags without the CPU; saving refuses both.
///
/// @param config Configuration with the optimization preset and target CPU to show.
/// @param catalog Presets the menu offers.
/// @return Flags as `build` would use them.
/// @throws std::runtime_error If the optimization preset is not supported.
[[nodiscard]] core::OptimizationFlags
menu_optimization_flags(core::DistroConfig config, const core::CpuPresetCatalog &catalog);
} // namespace alfs::tui
