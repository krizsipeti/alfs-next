#include "alfs/tui/CpuPresetChoices.hpp"

#include <exception>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::tui
{
namespace
{
/// @brief Describes a target architecture in the menu.
/// @param arch `x86_64`, `i686`, or `i586`.
/// @return Short description; the architecture itself for others.
/// @throws None.
std::string describe_arch(std::string_view arch)
{
    if (arch == "x86_64")
        return "64-bit PC";
    if (arch == "i686")
        return "32-bit PC (LFS only)";
    if (arch == "i586")
        return "32-bit PC, Pentium class (LFS only)";
    return std::string(arch);
}

/// @brief Joins texts with a separator, leaving out empty ones.
/// @param parts Texts in order.
/// @param separator Text put between two parts.
/// @return The joined text.
/// @throws None.
std::string join_parts(const std::vector<std::string> &parts, std::string_view separator)
{
    std::string joined;
    for (const std::string &part : parts)
    {
        if (part.empty())
            continue;
        if (!joined.empty())
            joined += separator;
        joined += part;
    }
    return joined;
}
} // namespace

MenuCpuPresets load_menu_cpu_presets(const std::vector<std::string> &paths)
{
    MenuCpuPresets presets;
    core::DistroConfig config;
    config.cpu_preset_paths = paths;
    try
    {
        presets.catalog = core::load_cpu_presets(config);
        return presets;
    }
    catch (const std::exception &error)
    {
        presets.error = error.what();
    }
    config.cpu_preset_paths.clear();
    try
    {
        presets.catalog = core::load_cpu_presets(config);
    }
    catch (const std::exception &error)
    {
        presets.error += std::string("; ") + error.what();
    }
    return presets;
}

std::vector<ValueChoice> cpu_preset_choices(const core::CpuPresetCatalog &catalog)
{
    std::vector<ValueChoice> choices;
    choices.reserve(catalog.presets().size());
    for (const core::CpuPreset &preset : catalog.presets())
    {
        const std::string year = preset.year > 0 ? std::to_string(preset.year) : std::string();
        std::string archs;
        for (const std::string &arch : preset.archs)
            archs += (archs.empty() ? "" : "/") + arch;
        const std::string origin =
            preset.origin == core::CpuPresetOrigin::User ? "user" : std::string();
        choices.push_back(
            {preset.id,
             join_parts({preset.name, join_parts({preset.vendor, preset.family, year}, " "), archs,
                         origin},
                        " · ")});
    }
    return choices;
}

std::vector<ValueChoice> target_arch_choices(const core::CpuPreset *cpu)
{
    const std::vector<std::string> archs =
        cpu == nullptr ? std::vector<std::string>{"x86_64", "i686"} : cpu->archs;
    std::vector<ValueChoice> choices;
    choices.reserve(archs.size());
    for (const std::string &arch : archs)
        choices.push_back({arch, describe_arch(arch)});
    return choices;
}

std::string target_cpu_status(const core::CpuPresetCatalog &catalog, std::string_view target_cpu,
                              std::string_view target_arch)
{
    if (target_cpu.empty())
        return {};
    const core::CpuPreset *cpu = catalog.find(target_cpu);
    if (cpu == nullptr)
        return "⚠ not a known CPU preset";
    if (!cpu->supports_arch(target_arch))
        return "⚠ does not run " + std::string(target_arch);
    return cpu->name;
}

std::string cpu_optimization_note(const core::CpuPreset *cpu, std::string_view preset)
{
    if (cpu == nullptr)
        return {};
    if (preset == "native")
        return "⚠ native builds for this host's processor; with target CPU " + cpu->id +
               " choose safe, aggressive, or custom.";
    if (preset == "custom")
        return "Custom flags are used as written; target CPU " + cpu->id + " adds nothing.";
    if (preset == "none")
        return "none keeps the book's flags; safe and aggressive add " + cpu->compiler_flags() +
               " for target CPU " + cpu->id + ".";
    return "Target CPU " + cpu->id + " adds " + cpu->compiler_flags() +
           " (Rust: -C target-cpu=" + cpu->rust_target_cpu() + ").";
}

core::OptimizationFlags menu_optimization_flags(core::DistroConfig config,
                                                const core::CpuPresetCatalog &catalog)
{
    const core::CpuPreset *cpu =
        config.target_cpu.empty() ? nullptr : catalog.find(config.target_cpu);
    if (cpu == nullptr || config.optimize_preset == "native")
    {
        config.target_cpu.clear();
        cpu = nullptr;
    }
    return config.effective_optimization_flags(cpu);
}
} // namespace alfs::tui
