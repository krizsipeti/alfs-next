#include "alfs/tui/CpuPresetChoices.hpp"

#include <algorithm>
#include <exception>
#include <set>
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

/// @brief Lists the user presets of a catalog that replace a shipped preset of the same ID.
///
/// @details The catalog keeps only the replacing preset, so the shipped presets are read
/// again on their own; when that fails (it succeeded a moment ago), none is marked.
///
/// @param catalog Shipped and user presets.
/// @return IDs of the replacing user presets.
/// @throws None.
std::set<std::string> replaced_shipped_ids(const core::CpuPresetCatalog &catalog)
{
    std::set<std::string> replaced;
    const bool has_user_presets =
        std::ranges::any_of(catalog.presets(), [](const core::CpuPreset &preset)
                            { return preset.origin == core::CpuPresetOrigin::User; });
    if (!has_user_presets)
        return replaced;
    core::CpuPresetCatalog shipped;
    try
    {
        shipped = core::load_cpu_presets(core::DistroConfig{});
    }
    catch (const std::exception &)
    {
        return replaced;
    }
    for (const core::CpuPreset &preset : catalog.presets())
    {
        const core::CpuPreset *original = shipped.find(preset.id);
        if (preset.origin == core::CpuPresetOrigin::User && original != nullptr &&
            original->origin == core::CpuPresetOrigin::Builtin)
            replaced.insert(preset.id);
    }
    return replaced;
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
        presets.replaced_ids = replaced_shipped_ids(presets.catalog);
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

std::string arch_for_cpu(const core::CpuPreset *cpu, std::string_view target_arch)
{
    if (cpu == nullptr || cpu->supports_arch(target_arch))
        return std::string(target_arch);
    return cpu->archs.front();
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
    return menu_optimization_flags(std::move(config), cpu);
}

core::OptimizationFlags menu_optimization_flags(core::DistroConfig config,
                                                const core::CpuPreset *cpu)
{
    if (config.optimize_preset == "native")
        cpu = nullptr;
    config.target_cpu = cpu == nullptr ? std::string() : cpu->id;
    return config.effective_optimization_flags(cpu);
}
} // namespace alfs::tui
